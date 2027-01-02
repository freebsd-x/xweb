// xwebview [--open] [address] — a browser on our own engine: parsing, style, layout and
// painting are all ours. Pages come over the network through the compositor's broker
// and xfetch, since this process runs sandboxed and can't open a socket. It's also the
// Browser app (apps/Browser.xapp), which builds this file in: there "Open in Chromium"
// hands the page to Chromium for what we can't do yet (scripts, forms, cookies).

#include <array>
#include <limits>
#include <cxxabi.h>
#include <exception>
#include <type_traits>
#include <typeinfo>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <malloc_np.h>
#include <poll.h>
#include <unistd.h>

#include <xkit/application.h>
#include "xkit/audio_stream.h"
#include "xkit/media_file.h"
#include "xkit/dialog.h"
#include "xkit/overlay.h"
#include <xkit/app_settings.h>
#include <xkit/clipboard.h>
#include <xkit/text_edit.h>
#include <xkit/translator.h>
#include <xkit/element.h>
#include <xkit/fetch.h>
#include <xkit/file_dialog.h>
#include <xkit/media_file.h>
#include <xkit/menu.h>
#include <xkit/print.h>
#include <xkit/print_pdf.h>
#include <xkit/render_node.h>
#include <xkit/shared_image.h>
#include <xkit/toast.h>
#include <xkit/video_decoder.h>
#include <xkit/web_data.h>
#include <xkit/widget.h>
#include <xkit/xbus_client.h>

#include <algorithm>
#include <strings.h>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstring>
#include <deque>
#include <filesystem>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <tuple>
#include <vector>

#include "shared/aside.h"
#include "shared/icons.h"
#include "shared/ime_text.h"
#include "shared/site_storage.h"
#include "shared/web_socket_stream.h"
#include "xserver/fetch_policy.h"
#include "xrender/font_manager.h"
#include FT_SIZES_H
#include "xweb/picture.h"
#include "xweb/css.h"
#include "xweb/encoding.h"
#include "xweb/focus.h"
#include "xweb/forms.h"
#include "xweb/query.h"
#include "xweb/html_parser.h"
#include "xweb/js.h"
#include "xweb/layout.h"
#include "xweb/paint.h"
#include "xweb/raster_cache.h"
#include "xweb/script.h"
#include "xweb/style.h"
#include "xweb/text_places.h"
#include "xweb/text_measurer.h"
#include "xweb/url.h"

// What the page has finished with goes back to the system: by default the allocator keeps all it
// ever had for itself (a chat open for five minutes held 120 MB and was counted for 550).
// (opt.retain, on by default here. Read by libc's malloc as the program starts, each made from this
// file: a tab's too.)
extern "C" {
extern const char* malloc_conf;
const char* malloc_conf = "retain:false";
}

using namespace fbx::xkit;
namespace fs = std::filesystem;
namespace web = fbx::xweb;

namespace {
void openInChromium(const std::string& url);   // (below: the Browser's other engine)

constexpr float kOffscreenMargin = 256;     // painted past the window, for smooth scrolling
constexpr float kMaxWindowHeight = 8192;
constexpr float kTabRowHeight = 40;   // the tabs: the window's title bar, over the toolbar
constexpr float kToolbarHeight = 44 + kTabRowHeight;
// What's of them over the page: nothing, while the page has the whole screen.
float g_bars = kToolbarHeight;
// The page's zoom (Ctrl+plus, Ctrl+minus, Ctrl+0): a CSS pixel is this many of the
// window's. The page is laid out as if the window were 1/zoom its size and drawn zoom
// times as large, so text stays sharp and wraps to the window. One per tab (a process
// each). What the page reckons in (window sizes, where it is on the screen, the
// toolbar's height) is in its pixels: the window's divided by the zoom.
float g_zoom = 1.0f;
// The last thing done here was a key, not the pointer.
bool g_keys_last = false;
// The window's size in the page's pixels (0 while it isn't known).
std::pair<float, float> pageWindowSize() {
    int w = 0, h = 0;
    XApplication::windowSize(w, h);
    return {w > 0 ? static_cast<float>(w) / g_zoom : 0.0f, h > 0 ? static_cast<float>(h) / g_zoom : 0.0f};
}
// The page's viewport, as media queries and scripts see it.
std::pair<float, float> pageViewport() {
    const auto [w, h] = pageWindowSize();
    return {w > 0 ? w : 1000.0f, h > 0 ? h - g_bars / g_zoom : 800.0f};
}
// The tab row asked for again, at once: after a tab is opened, shown, moved, or this
// process has taken one over (set in webViewMain; it's asked for every second anyway).
std::function<void()> g_tabs_changed;
void tabsChanged(bool = true) {
    if (g_tabs_changed) g_tabs_changed();
}
constexpr float kNavButtonWidth = 36;   // Back, Forward, Reload, Home: an icon each
constexpr size_t kMaxSheets = 256;          // stylesheets one page can make us fetch (theverge.com has 66)
constexpr size_t kMaxImages = 2048;          // (inven.co.kr: 256 thumbnails first, then no logo; memory is kMaxPagePixels's)
constexpr size_t kImageWorkers = 8;
constexpr size_t kImagesAtOnce = 16;   // asked for at each layout, nearest first
constexpr uint64_t kMaxImagePixels = 40'000'000;     // one image
constexpr uint64_t kMaxPagePixels = 120'000'000;     // all of a page's, about 480 MB
constexpr uint64_t kMaxRasterCachePixels = 32'000'000;   // SVG, gradients and masks we've drawn, about 128 MB
constexpr size_t kMaxLocalFile = 32u << 20;
constexpr auto kRelayoutEvery = std::chrono::milliseconds(200);
constexpr size_t kFontWorkers = 4;
constexpr size_t kMaxPageFonts = 256;   // fetched for one page
// The longest a page's scripts wait for its stylesheets to be fetched before they're
// fetched too.
constexpr auto kScriptsAfterSheets = std::chrono::milliseconds(1500);
constexpr int kImagesInFlight = 6;            // a page's pictures being fetched at once, its batches together
constexpr int kImagesInFlightWithFonts = 2;   // while a web font comes: text first (brunch.co.kr's fonts shared
                                              // its CDN with a dozen 1 MB thumbnails, and took 8 s instead of 1)

// How many fetches of each kind are on their way: pictures wait their turn behind fonts, as
// Chrome holds back its low-priority requests while the page's text is still coming.
struct NetGate {
    std::mutex mutex;
    std::condition_variable changed;
    int images = 0, fonts = 0;
    int shown_waiting = 0;   // pictures on the screen waiting their turn: they go first
    static NetGate& get() {
        static NetGate gate;
        return gate;
    }
    // A picture's turn (false: the page went first, so nothing more is wanted). `shown`:
    // whether it's on the screen now (asked again while it waits: the page moves).
    template <typename Live, typename Shown> bool enterImage(Live live, Shown shown) {
        std::unique_lock<std::mutex> lock(mutex);
        bool counted = false;
        const auto uncount = [&] {
            if (counted) --shown_waiting;
            counted = false;
        };
        while (true) {
            const bool mine = shown();
            if (mine && !counted) { ++shown_waiting; counted = true; }
            if (!mine) uncount();
            const bool room = images < (fonts > 0 ? kImagesInFlightWithFonts : kImagesInFlight);
            if (room && (mine || shown_waiting == 0)) break;
            if (!live()) {
                uncount();
                return false;
            }
            changed.wait_for(lock, std::chrono::milliseconds(100));
        }
        uncount();
        ++images;
        return true;
    }
    void leaveImage() {
        { std::lock_guard<std::mutex> lock(mutex); --images; }
        changed.notify_all();
    }
    void enterFont() { std::lock_guard<std::mutex> lock(mutex); ++fonts; }
    void leaveFont() {
        { std::lock_guard<std::mutex> lock(mutex); --fonts; }
        changed.notify_all();
    }
};

// A file field's words in the desktop's language, on a page with scripts or without.
void sayFileWords() {
    static std::string in = "?";
    const std::string& now = fbx::xkit::Translator::global().language();
    if (in == now) return;
    in = now;
    web::fileWords() = {fbx::xkit::tr("Choose File"), fbx::xkit::tr("No file chosen"), fbx::xkit::tr("{0} files")};
}

std::string lowerCase(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; });
    return s;
}

std::string escapeHtml(std::string_view in) {
    std::string out;
    for (const char c : in) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else out += c;
    }
    return out;
}

// ── Getting things ────────────────────────────────────────────────────────────

struct Resource {
    bool ok = false;
    std::string body, final_url, content_type, error;
    uint32_t http_status = 0;
    // A page gone to that's a file to keep (load's `page`): nothing of it fetched.
    bool download = false;
    std::string download_name;
    bool download_attachment = false;   // the site said it's to keep (not to show)
};

// Whether a stylesheet's response is one, as HTML has it: an ok status, and text/css (or
// no type at all; or anything from the page's own site, in quirks mode). fortran-lang.org
// links href="True", a 404's HTML page, and its rules shrank every link in the header.
bool sheetUsable(const Resource& got, const std::string& page_url, bool quirks) {
    if (!got.ok || (got.http_status != 0 && (got.http_status < 200 || got.http_status >= 300))) return false;
    std::string type = got.content_type.substr(0, got.content_type.find(';'));
    std::erase_if(type, [](char c) { return c == ' ' || c == '\t'; });
    for (char& c : type) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return type.empty() || type == "text/css" || (quirks && web::sameSite(page_url, got.final_url.empty() ? page_url : got.final_url));
}

// The folder of the local page we were started on, opened before the sandbox: pages in
// it can reach what's beside them, and capability mode keeps them from leaving it.
int g_local_root = -1;
std::string g_local_root_path;   // as a file URL's path, ending in '/'

std::string percentDecoded(std::string_view in) {
    std::string out;
    for (size_t i = 0; i < in.size(); ++i) {
        const auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1; };
        if (in[i] == '%' && i + 2 < in.size() && hex(in[i + 1]) >= 0 && hex(in[i + 2]) >= 0) {
            out += static_cast<char>(hex(in[i + 1]) * 16 + hex(in[i + 2]));
            i += 2;
        } else {
            out += in[i];
        }
    }
    return out;
}

Resource loadLocal(const web::Url& url) {
    Resource r;
    r.final_url = url.toString();
    const std::string path = percentDecoded(url.path);
    if (g_local_root < 0 || !path.starts_with(g_local_root_path)) {
        r.error = "This page can't open files outside its own folder.";
        return r;
    }
    const std::string relative = path.substr(g_local_root_path.size());
    const fs::path parts(relative);
    if (relative.empty() || std::any_of(parts.begin(), parts.end(), [](const fs::path& p) { return p == ".."; })) {
        r.error = "This page can't open files outside its own folder.";
        return r;
    }
    const int fd = ::openat(g_local_root, relative.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        r.error = "The file can't be read.";
        return r;
    }
    if (!readAllFd(fd, r.body, kMaxLocalFile)) {
        ::close(fd);
        r.error = "The file can't be read.";
        return r;
    }
    ::close(fd);
    const std::string lower = lowerCase(relative);
    r.content_type = lower.ends_with(".css") ? "text/css" : lower.ends_with(".txt") ? "text/plain" : lower.ends_with(".html") || lower.ends_with(".htm") ? "text/html" : "";
    r.ok = true;
    return r;
}

// What a page's request for one of its files says it came from: as browsers do by
// default (strict-origin-when-cross-origin), the page's address to its own origin, its
// origin to another, nothing from https to http. Image hosts refuse requests without one
// (dcinside.com's thumbnails: 403).
std::string referrerFor(const std::string& page_url, const std::string& target) {
    const web::Url from = web::parseUrl(page_url), to = web::parseUrl(target);
    if ((from.scheme != "http" && from.scheme != "https") || (to.scheme != "http" && to.scheme != "https")) return {};
    if (from.scheme == "https" && to.scheme == "http") return {};
    if (from.scheme == to.scheme && from.authority == to.authority) return from.withoutFragment();
    return from.scheme + "://" + from.authority + "/";
}

// `cookies`: for a page or the page's own site's files (see kFetchCookies). `referrer`:
// the Referer it's sent with, if any. `page`: a page gone to, which may turn out to be a
// file to keep (then `download`, and nothing more is fetched).
Resource load(const std::string& address, bool cookies = false, const std::string& referrer = {}, bool page = false) {
    {
        Resource inline_data;
        if (web::decodeDataUrl(address, inline_data.body, inline_data.content_type)) {
            inline_data.ok = true;
            inline_data.final_url = address;
            return inline_data;
        }
    }
    const web::Url url = web::parseUrl(address);
    if (url.scheme == "file") return loadLocal(url);
    Resource r;
    r.final_url = address;
    if (address == "about:blank") {   // an empty page, as in every browser
        r.ok = true;
        r.content_type = "text/html";
        return r;
    }
    if (url.scheme != "http" && url.scheme != "https") {
        r.error = fbx::xkit::trf("This address isn't something a browser can open here: {0}", {url.scheme + ":"});
        return r;
    }
    // A fragment isn't sent to the server.
    auto got = page ? fbx::xkit::fetchPageBlocking(url.withoutFragment(), cookies)
                    : fbx::xkit::fetchFileBlocking(url.withoutFragment(), cookies, referrer);
    r.http_status = got.http_status;
    switch (got.status) {
        case fbx::shared::FetchStatus::Download:
            r.download = true;
            r.final_url = got.final_url.empty() ? url.withoutFragment() : got.final_url;
            r.content_type = lowerCase(got.content_type);
            r.download_name = got.download_name;
            r.download_attachment = got.download_attachment;
            break;
        case fbx::shared::FetchStatus::Ok:
            r.ok = true;
            r.body = std::move(got.body);
            r.content_type = lowerCase(got.content_type);
            r.final_url = got.final_url;
            if (url.has_fragment) r.final_url += "#" + url.fragment;
            break;
        case fbx::shared::FetchStatus::Denied: r.error = "This address isn't allowed."; break;
        case fbx::shared::FetchStatus::TooLarge: r.error = "That's too large to open."; break;
        case fbx::shared::FetchStatus::Unavailable: r.error = "The connection service isn't running."; break;
        case fbx::shared::FetchStatus::BadRequest: r.error = "That address is too long."; break;
        default: r.error = "The site can't be reached."; break;
    }
    return r;
}

// Where an address is from, as a page's scripts are told it ("https://example.org").
std::string originOf(const std::string& address) {
    const web::Url u = web::parseUrl(address);
    return u.scheme + "://" + u.authority;
}
bool sameOrigin(const std::string& page, const std::string& address) {
    if (address.starts_with("data:") || address.starts_with("blob:")) return true;
    return originOf(page) == originOf(address);
}
// Whether what was fetched (with no cookies) says a page from there may read it.
bool letsRead(const fbx::xkit::WebFetchResult& got, const std::string& origin) {
    for (const auto& [name, value] : got.headers)
        if (name == "access-control-allow-origin") return value == "*" || value == origin;
    return false;
}
// Another site's picture, for an <img crossorigin>: whether the page may read it, too.
// (One it may not is shown all the same, where browsers don't show it at all.)
Resource loadCors(const std::string& page, const std::string& address, bool& readable) {
    const std::string origin = originOf(page), referrer = referrerFor(page, address);
    std::vector<std::pair<std::string, std::string>> headers{{"Origin", origin}};
    if (!referrer.empty()) headers.emplace_back("Referer", referrer);
    auto got = fbx::xkit::scriptWebBlocking("GET", web::parseUrl(address).withoutFragment(), headers, {}, false);
    Resource r;
    readable = letsRead(got, origin);
    r.ok = got.ok();
    r.http_status = got.http_status;
    r.final_url = got.final_url.empty() ? address : got.final_url;
    r.content_type = lowerCase(got.content_type);
    r.body = std::move(got.body);
    if (!r.ok) r.error = "The site can't be reached.";
    return r;
}

// A thread that's waited for. Where the system can't make one just then (memory is short),
// std::thread throws, and nothing caught it: the tab ended. So the work is done here and
// now instead: slower, and whole. (Threads nobody waits for: fbx::aside.)
template <class F>
std::thread threadOrHere(F work) {
    try { return std::thread(work); } catch (const std::system_error&) {}
    work();
    return {};
}

// Several at once, the answers in the same order: a page's stylesheets and scripts,
// which fetched one after another took seconds (bbc.com's 40 scripts: 3.6 s).
constexpr size_t kFetchWorkers = 8;
std::vector<Resource> loadAll(const std::vector<std::string>& urls, const std::string& page_url,
                              const std::atomic<uint64_t>& generation, uint64_t mine,
                              const std::function<void(const std::string& url, Resource& got)>& each = {}) {
    std::vector<Resource> out(urls.size());
    std::atomic<size_t> next{0};
    const auto work = [&] {
        for (size_t i; (i = next.fetch_add(1)) < urls.size();) {
            if (generation.load() != mine) return;
            const auto t0 = std::chrono::steady_clock::now();
            out[i] = load(urls[i], web::sameSite(page_url, urls[i]), referrerFor(page_url, urls[i]));
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (each) each(urls[i], out[i]);
            static const bool perf = std::getenv("XWEB_DEBUG_PERF") != nullptr;
            if (perf && ms > 1000)
                std::fprintf(stderr, "[perf] slow fetch %.0f ms (%s, %d): %s\n", ms, out[i].ok ? "ok" : "failed", out[i].http_status, urls[i].c_str());
        }
    };
    const size_t n = std::min(kFetchWorkers, urls.size());
    std::vector<std::thread> threads;
    for (size_t i = 1; i < n; ++i) {
        try { threads.emplace_back(work); } catch (const std::system_error&) { break; }   // (fewer take it all)
    }
    if (n) work();
    for (std::thread& t : threads) t.join();
    return out;
}

// A form's POST: only to the web, never to a file.
Resource loadPost(const web::FormSubmission& sub, bool cookies = true) {
    Resource r;
    r.final_url = sub.url;
    const web::Url url = web::parseUrl(sub.url);
    if (url.scheme != "http" && url.scheme != "https") {
        r.error = "This form can't be sent from here.";
        return r;
    }
    auto got = postWebBlocking(url.withoutFragment(), sub.content_type, sub.body, cookies);
    r.http_status = got.http_status;
    if (got.status == fbx::shared::FetchStatus::Ok) {
        r.ok = true;
        r.body = std::move(got.body);
        r.content_type = lowerCase(got.content_type);
        r.final_url = got.final_url;
    } else if (got.status == fbx::shared::FetchStatus::Denied) {
        r.error = "This address isn't allowed.";
    } else if (got.status == fbx::shared::FetchStatus::BadRequest) {
        r.error = "This form is too large to send.";
    } else {
        r.error = "The site can't be reached.";
    }
    return r;
}

// A code point as UTF-8.
std::string utf8Of(char32_t cp) {
    std::string out;
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    else { out += static_cast<char>(0xF0 | (cp >> 18)); out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    return out;
}

// ── A loaded page ─────────────────────────────────────────────────────────────

// An image a WebGL canvas draws in and our window shows.
struct CanvasOnGpu final : web::GpuImage {
    std::shared_ptr<fbx::xkit::SharedImage> shared;
    uint64_t shown = 0;   // the canvas's frame it's named for
    ~CanvasOnGpu() override { if (shared) shared->fd = fd; }   // (never imported: closed there)
};

struct LoadedImage {
    std::vector<uint8_t> pixels;
    uint32_t width = 0, height = 0;
    uint32_t id = 0;
    std::shared_ptr<const web::SvgImage> svg;   // drawn at whatever size it's shown, instead
    bool readable = false;   // a page's scripts may read its pixels (from a canvas it's drawn on)
    std::shared_ptr<const web::Raster> raster;   // a canvas's pixels, shared with it, rather than these
    [[nodiscard]] const std::vector<uint8_t>& shownPixels() const noexcept { return raster ? raster->rgba : pixels; }
    // Its pixels for a canvas to draw: handed over once (`raster`'s from then on), not
    // copied. (11st.co.kr's banner draws 20 pictures a frame: each was copied, twice.)
    std::shared_ptr<const web::Raster> shared() {
        if (!raster || raster->tainted == readable) {
            auto r = std::make_shared<web::Raster>();
            r->width = width;
            r->height = height;
            if (raster) r->rgba = raster->rgba;
            else r->rgba = std::move(pixels);
            r->tainted = !readable;
            raster = std::move(r);
            pixels = {};
        }
        return raster;
    }
};

// A <video>'s playing: fetched whole, decoded off the UI thread, its frames shown as the
// image web::videoSource(node) names, its sound through the audio service.
// A video's bytes as they're fetched, a part at a time: shared by the players of one
// address on a page (posco.co.kr has three of the same 90 MB video), each part fetched once.
struct VideoParts {
    static constexpr int64_t kChunk = 2 << 20;
    static constexpr size_t kKept = 12;
    std::mutex mu;
    int64_t total = 0;   // once the first answer says
    bool readable = false;   // (and whether the page's scripts may read its pictures)
    std::map<int64_t, std::shared_future<std::shared_ptr<const std::string>>> have;
    std::deque<int64_t> order;
};

// A video's decoder let go of off the UI thread: its thread may be waiting on the network,
// and letting go waits for that.
inline void retireVideo(std::shared_ptr<fbx::xkit::VideoDecoder> decoder) {
    if (decoder) fbx::aside([d = std::move(decoder)]() mutable { d.reset(); });
}

// A page's sound files are decoded two at a time: a game gives dozens at once.
struct DecodeQueue {
    struct Item {
        std::weak_ptr<const void> page;
        std::function<void()> work;
    };
    std::mutex mutex;
    std::deque<Item> waiting;
    int running = 0;
    static DecodeQueue& get() {
        static DecodeQueue& q = *new DecodeQueue;   // (its threads may outlast main())
        return q;
    }
    // What waits for a page that has gone (its files with it) is let go of.
    void dropGone() {
        std::vector<Item> gone;   // (ended after the lock is)
        const std::lock_guard lock(mutex);
        for (Item& i : waiting) if (i.page.expired()) gone.push_back(std::move(i));
        std::erase_if(waiting, [](const Item& i) { return !i.work || i.page.expired(); });
    }
};
void decodeAside(std::weak_ptr<const void> page, std::function<void()> work) {
    DecodeQueue& q = DecodeQueue::get();
    q.dropGone();
    {
        const std::lock_guard lock(q.mutex);
        q.waiting.push_back({std::move(page), std::move(work)});
        if (q.running >= 2) return;
        ++q.running;
    }
    fbx::aside([] {
        DecodeQueue& q = DecodeQueue::get();
        for (;;) {
            std::function<void()> next;
            {
                const std::lock_guard lock(q.mutex);
                if (q.waiting.empty()) {
                    --q.running;
                    return;
                }
                next = std::move(q.waiting.front().work);
                q.waiting.pop_front();
            }
            next();
        }
    });
}

// The user's last click or key (UI thread): what lets a video play with sound.
std::chrono::steady_clock::time_point g_last_activation{};

// A video that's watched keeps the screen on, whichever tab it's in: each of its pictures says
// so, and once none has for a few seconds (paused, ended, its page or tab gone) it's let go of.
// UI thread.
bool g_watching = false;
std::chrono::steady_clock::time_point g_watched_at{};
void holdScreen(bool on) {
    fbx::xkit::XBusClient* bus = XApplication::getBus();
    if (on == g_watching || !bus) return;
    g_watching = on;
    bus->Call("com.freebsdx.Idle", static_cast<uint32_t>(on ? fbx::shared::IdleOpcode::Hold : fbx::shared::IdleOpcode::Release), {}, nullptr);
}
void watched() {
    g_watched_at = std::chrono::steady_clock::now();
    holdScreen(true);
}
void watchedStill() {
    if (g_watching && std::chrono::steady_clock::now() - g_watched_at > std::chrono::seconds(4)) holdScreen(false);
}

// The camera, as the desktop gives its pictures (CameraOpcode::Preview): read from a pipe on
// a thread of its own, the latest one kept. Let go of, its pipe is closed within a moment, which
// ends the camera.
class CameraFeed {
public:
    static constexpr uint32_t kWidth = fbx::shared::kCameraPreviewWidth, kHeight = fbx::shared::kCameraPreviewHeight;
    // `heard` (UI thread): true for a new picture, false once there are no more.
    CameraFeed(fbx::xserver::UniqueFd pipe, std::function<void(bool)> heard) : in_(std::make_shared<In>()) {
        in_->pipe = std::move(pipe);
        in_->heard = std::move(heard);
        fbx::aside([in = in_] {
            std::vector<uint8_t> next(size_t{kWidth} * kHeight * 4);
            size_t have = 0;
            while (!in->quit) {
                pollfd p{in->pipe.get(), POLLIN, 0};
                const int ready = ::poll(&p, 1, 200);
                if (ready < 0 && errno != EINTR) break;
                if (ready <= 0) continue;
                const ssize_t n = ::read(in->pipe.get(), next.data() + have, next.size() - have);
                if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                if (n <= 0) break;
                if ((have += static_cast<size_t>(n)) < next.size()) continue;
                have = 0;
                {
                    std::lock_guard<std::mutex> lock(in->mu);
                    in->latest.swap(next);
                }
                next.resize(size_t{kWidth} * kHeight * 4);
                if (!in->due.exchange(true)) tell(in, true);
            }
            in->pipe = {};
            tell(in, false);
        });
    }
    ~CameraFeed() { in_->quit = true; }
    CameraFeed(const CameraFeed&) = delete;
    CameraFeed& operator=(const CameraFeed&) = delete;
    [[nodiscard]] std::vector<uint8_t> picture() const {
        std::lock_guard<std::mutex> lock(in_->mu);
        return in_->latest;
    }

private:
    struct In {
        fbx::xserver::UniqueFd pipe;
        std::function<void(bool)> heard;
        std::atomic<bool> quit{false}, due{false};   // (due: a picture's waiting for the UI thread)
        std::mutex mu;
        std::vector<uint8_t> latest;
    };
    static void tell(const std::shared_ptr<In>& in, bool picture) {
        XApplication::post([in, picture] {
            if (picture) in->due = false;
            if (!in->quit) in->heard(picture);
        });
    }
    std::shared_ptr<In> in_;
};

struct VideoPlayer {
    bool camera = false;                // it shows the camera: no address, no decoder
    std::chrono::steady_clock::time_point camera_from{};   // (since its first picture)
    std::string url;
    std::shared_ptr<fbx::xkit::VideoDecoder> decoder;   // once it's loaded
    bool loading = false, failed = false;
    bool want_play = false, loop = false;
    double rate = 1, seek_to = -1;      // asked for before it loaded
    // Protected, and without a key it needs: opened once the page has given that (those it
    // had when it was last tried).
    bool needs_keys = false;
    std::vector<web::MediaKey> keys;
    uint64_t version = 0;               // the frame shown
    bool shown_early = false, resized = false;   // shown while a script ran, the page not told yet; and it was of a new size
    double time_said = 0;               // when "timeupdate" was last said (seconds)
    uint32_t shown_w = 0, shown_h = 0;   // its pictures' size, as last shown
    // Sound: muted (the page's say, its muted attribute to begin with) and its volume;
    // heard only once a user's click or key started it, as browsers allow.
    bool muted = true, sound_allowed = false;
    std::atomic<bool> readable{false};   // the page's scripts may read its pictures (from a canvas)
    double volume = 1;
    uint32_t stream_id = 0;             // its audio service stream, once open
    bool stream_asked = false;
    std::atomic<bool> frame_due{false}; // a frame's waiting for the UI thread
    // A MediaSource's (blob: URL): the stream read, and what stops a read waiting on it.
    std::shared_ptr<web::MediaStream> stream, audio_stream;   // (the sound's, when apart)
    std::shared_ptr<std::atomic<bool>> stream_cancel;
    ~VideoPlayer() {
        if (stream_cancel) {   // (a decoder waiting for more of the stream: not any more)
            *stream_cancel = true;
            if (stream) stream->wake();
            if (audio_stream) audio_stream->wake();
        }
        if (stream_id) {   // (the window's bus: a player goes on the UI thread, with its page)
            if (fbx::xkit::XBusClient* bus = XApplication::getBus())
                bus->Call("com.freebsdx.Audio", static_cast<uint32_t>(fbx::shared::AudioOpcode::CloseStream),
                          {reinterpret_cast<const uint8_t*>(&stream_id), sizeof(stream_id)}, [](const fbx::shared::XBusMessage&) {});
        }
        retireVideo(std::move(decoder));
    }
};

struct Page {
    ~Page() { DecodeQueue::get().dropGone(); }
    Page() : forms(own_forms) {}
    // A blank frame's, live: its document is among its owner's nodes, and its scripts and
    // what its controls hold are its owner's.
    Page(std::shared_ptr<Page> in, web::Node* root)
        : doc(std::make_unique<web::Document>(root)), url(in->url), base(in->base), own_forms(), forms(in->forms), charset(in->charset), script(in->script), live_in(std::move(in)) {}
    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;
    std::unique_ptr<web::Document> doc;
    // How many times it's been changed (by its scripts, or typed into): a frame's layout is
    // kept while this, and what else it's laid out from, stay the same.
    mutable uint64_t changes = 0;
    std::string url;       // where it really came from
    std::string base;      // what its relative links are relative to
    std::map<std::string, std::string> sheets;   // by absolute URL
    std::map<std::string, std::shared_ptr<LoadedImage>> images;   // by absolute URL, UI thread only
    std::set<std::string> requested;   // images asked for, loaded or not; UI thread only
    // The user has clicked or typed in it (a browser's "sticky activation"): its videos may
    // be heard from then on, played or unmuted by its own controls a while later.
    bool activated = false;
    float told_across = 0;
    float told_scroll = 0;   // where its scripts last heard it was scrolled to
    std::chrono::steady_clock::time_point shown_at{};
    uint64_t shown_as = 0;   // the browser's generation_ it was shown at
    [[nodiscard]] bool here(uint64_t now) const { return shown_as != 0 && shown_as == now; }
    // Those still to be fetched, and how many threads are at it.
    struct ImageJob {
        std::string url;
        bool cors = false;              // an <img crossorigin> wants it
        std::optional<Resource> blob;   // a blob: URL's, read from the page when it was asked for
    };
    std::mutex image_mutex;
    std::deque<ImageJob> image_queue;
    size_t image_workers = 0;
    std::multiset<std::string> images_asked;   // by its scripts, about to be requested; UI thread only
    std::set<std::string> cors_images;   // those asked for with a crossorigin attribute; UI thread only
    // Images shown where the page is now, by the last layout: fetched before the rest
    // (hanatour.com's first picture waited 7 s behind 80 the page had further down).
    std::mutex shown_mutex;
    std::unordered_set<std::string> shown_images;
    [[nodiscard]] bool shown(const std::string& url) {
        std::lock_guard<std::mutex> lock(shown_mutex);
        return shown_images.count(url) > 0;
    }
    std::set<std::string> failed_images;   // asked for and not had; UI thread only
    std::map<const web::Node*, std::shared_ptr<VideoPlayer>> videos;   // UI thread only
    std::map<std::string, std::weak_ptr<VideoParts>> video_parts;   // by address; UI thread only
    std::function<void(const web::Node*)> video_laid_out;   // a <video> layout came to (UI thread)
    uint64_t pixels = 0;
    bool fonts_known = false;   // its @font-face rules are in force, and what they need asked for
    std::vector<web::WebFontFace> fonts_seen;   // those rules, as last put in force
    std::set<std::string> fonts_asked;          // those fetched, or tried, by their first address; UI thread only
    web::FormState own_forms;
    web::FormState& forms;      // what its controls hold; UI thread only
    std::map<std::string, std::string> scripts;   // external scripts' text, by absolute URL
    // Those on their way (nothing: not had). UI thread only, once it's shown.
    std::map<std::string, std::shared_future<std::optional<std::string>>> coming_scripts;
    std::string charset;   // what the page itself was in (empty: UTF-8, as nothing said otherwise)
    std::set<std::string> sheets_requested;   // stylesheets asked for after it was shown; UI thread only
    std::shared_ptr<web::PageScript> script;      // its scripts' world; UI thread only. After doc, which it refers to
    std::shared_ptr<Page> live_in;                // a blank frame's: the page it's in, whose its nodes and scripts are
    uint64_t frames_seen = 0;                     // script->frameChanges() when its frames were last drawn
};

// Whether its scripts have changed it since asked (and counted, if they have).
template <class P>
static bool dirtied(const P& page) {
    if (page->live_in) return false;   // (its owner's to say; what's changed in it, noteFrames())
    if (!page->script->takeDirty()) return false;
    ++page->changes;
    return true;
}

// scheme://host[:port], as a page's origin is said.
std::string webOrigin(const std::string& url) {
    const web::Url u = web::parseUrl(url);
    if (u.scheme != "http" && u.scheme != "https") return "null";
    return u.scheme + "://" + u.authority;
}

// Whether a message posted for `target` (postMessage's targetOrigin: "*", or a URL whose
// origin it's for) may go to the page at `url`.
bool originAllows(const std::string& target, const std::string& url) {
    if (target == "*") return true;
    return webOrigin(target) == webOrigin(url) && webOrigin(url) != "null";
}

std::string findBase(const web::Document& doc, const std::string& url) {
    std::vector<const web::Node*> todo{doc.root()};
    while (!todo.empty()) {
        const web::Node* n = todo.back();
        todo.pop_back();
        if (n->isHtml("base"))
            if (const std::string* href = n->attr("href")) return web::resolveUrl(url, *href);
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
    }
    return url;
}

// Stylesheets the page links to, and what those import.
void loadSheets(Page& page, const std::atomic<uint64_t>& generation, uint64_t mine) {
    std::deque<std::string> queue;
    std::vector<const web::Node*> todo{page.doc->root()};
    while (!todo.empty()) {
        const web::Node* n = todo.back();
        todo.pop_back();
        if (n->isHtml("link")) {
            const std::string* rel = n->attr("rel");
            const std::string* href = n->attr("href");
            const std::string* as = n->attr("as");
            // Stylesheets, and styles preloaded to become one (loadCSS: samsung.com/sec).
            if (rel && href && (lowerCase(*rel).find("stylesheet") != std::string::npos ||
                                (lowerCase(*rel).find("preload") != std::string::npos && as && lowerCase(*as) == "style")))
                queue.push_back(web::resolveUrl(page.base, *href));
        } else if (n->isHtml("style")) {
            for (const std::string& ref : web::css::parseStylesheet(n->textContent()).imports)
                queue.push_back(web::resolveUrl(page.base, ref));
        }
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
    }
    // A wave at a time: the sheets we know of together, then what they @import.
    size_t fetched = 0;
    while (!queue.empty() && fetched < kMaxSheets && generation.load() == mine) {
        std::vector<std::string> wave;
        std::set<std::string> in_wave;
        while (!queue.empty() && fetched + wave.size() < kMaxSheets) {
            std::string url = std::move(queue.front());
            queue.pop_front();
            if (!page.sheets.count(url) && in_wave.insert(url).second) wave.push_back(std::move(url));
        }
        fetched += wave.size();
        std::vector<Resource> got = loadAll(wave, page.url, generation, mine);
        for (size_t i = 0; i < wave.size(); ++i) {
            const bool usable = sheetUsable(got[i], page.url, page.doc && page.doc->quirks);
            if (std::getenv("XWEB_DEBUG_FONTS"))
                std::fprintf(stderr, "[sheet] %s: status %u, %s, %zu bytes%s\n", wave[i].c_str(), got[i].http_status, got[i].content_type.c_str(), got[i].body.size(), usable ? "" : " (not used)");
            std::string css = usable ? web::decodeToUtf8(got[i].body, got[i].content_type) : std::string{};
            for (const std::string& ref : web::css::parseStylesheet(css).imports) queue.push_back(web::resolveUrl(wave[i], ref));
            page.sheets[wave[i]] = std::move(css);
        }
    }
}

// The page's external scripts, fetched with its stylesheets, so they run in order;
// and its modules with everything they import, so the graph is there when they run.
void loadScripts(Page& page, const std::atomic<uint64_t>& generation, uint64_t mine) {
    constexpr size_t kMaxScripts = 100;
    constexpr size_t kMaxModules = 400;
    constexpr size_t kMaxScriptBytes = 16 << 20;   // YouTube's app is 10.8 MB (parsing takes ~50x its size in memory)
    constexpr size_t kMaxTotalBytes = 64 << 20;
    std::vector<const web::Node*> todo{page.doc->root()};
    std::vector<std::string> urls, async_urls;
    std::map<std::string, std::string> charsets;   // a script's charset attribute, by URL
    std::deque<std::pair<std::string, std::string>> modules;   // (its URL, its source if inline)
    web::js::ImportMap import_map;
    while (!todo.empty() && urls.size() + async_urls.size() < kMaxScripts) {
        const web::Node* n = todo.back();
        todo.pop_back();
        if (n->isHtml("script")) {
            const std::string* type = n->attr("type");
            const std::string t = type ? lowerCase(*type) : "";
            const std::string* src = n->attr("src");
            if (t == "importmap") {
                import_map.add(n->textContent(), page.base);
            } else if (t == "module") {
                if (src) modules.emplace_back(web::resolveUrl(page.base, *src), std::string{});
                else modules.emplace_back(std::string{}, n->textContent());
            } else if (src && !n->attr("nomodule") && (t.empty() || t.find("javascript") != std::string::npos || t == "text/ecmascript")) {
                const std::string url = web::resolveUrl(page.base, *src);
                (n->attr("async") ? async_urls : urls).push_back(url);
                if (const std::string* cs = n->attr("charset")) charsets[url] = *cs;
            }
        }
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
    }
    size_t total = 0;
    // What's been fetched ahead, all at once, to be taken in order below.
    std::map<std::string, Resource> ahead;
    // The classic ones: each a promise its page has, from threads nobody waits for: each runs
    // when it's here and its turn has come, whatever comes after it. (Async ones last.)
    {
        struct Job {
            std::string url, charset;
            std::promise<std::optional<std::string>> got;
        };
        struct Jobs {
            std::vector<Job> list;
            std::atomic<size_t> next{0};
        };
        auto jobs = std::make_shared<Jobs>();
        std::vector<std::string> all = urls;
        all.insert(all.end(), async_urls.begin(), async_urls.end());
        for (const std::string& url : all) {
            if (page.coming_scripts.count(url)) continue;
            const auto cs = charsets.find(url);
            Job& j = jobs->list.emplace_back(url, cs != charsets.end() ? cs->second : page.charset);
            page.coming_scripts[url] = j.got.get_future().share();
        }
        for (size_t i = 0; i < std::min(kFetchWorkers, jobs->list.size()); ++i)
            fbx::aside([jobs, page_url = page.url, &generation, mine] {
                for (size_t k; (k = jobs->next.fetch_add(1)) < jobs->list.size();) {
                    Job& j = jobs->list[k];
                    std::optional<std::string> body;
                    if (generation.load() == mine) {
                        Resource r = load(j.url, web::sameSite(page_url, j.url), referrerFor(page_url, j.url));
                        std::string type = r.content_type;
                        if (web::detectCharset({}, type).empty()) type = "text/javascript; charset=" + (j.charset.empty() ? std::string("utf-8") : j.charset);
                        if (r.ok && r.http_status < 400 && r.body.size() <= kMaxScriptBytes) body = web::decodeToUtf8(r.body, type);
                        if (body) web::js::parseAhead(*body, false);
                    }
                    j.got.set_value(std::move(body));
                }
            });
    }
    // A script that doesn't say is in its charset attribute's encoding, else the page's
    // (yes24's EUC-KR scripts).
    const auto decode = [&](const std::string& url, Resource& r) {
        std::string type = r.content_type;
        if (web::detectCharset({}, type).empty()) {
            const auto it = charsets.find(url);
            const std::string cs = it != charsets.end() ? it->second : page.charset;
            type = "text/javascript; charset=" + (cs.empty() ? std::string("utf-8") : cs);
        }
        r.body = web::decodeToUtf8(r.body, type);
    };
    const auto fetchAhead = [&](std::vector<std::string> wanted) {
        std::erase_if(wanted, [&](const std::string& url) { return page.scripts.count(url) || ahead.count(url); });
        std::sort(wanted.begin(), wanted.end());
        wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
        // Decoded and parsed as each comes, on the thread that fetched it.
        std::vector<Resource> got = loadAll(wanted, page.url, generation, mine, [&](const std::string& url, Resource& r) {
            if (!r.ok || r.http_status >= 400 || r.body.size() > kMaxScriptBytes) return;
            decode(url, r);
            web::js::parseAhead(r.body, true);
        });
        for (size_t i = 0; i < wanted.size(); ++i) ahead[wanted[i]] = std::move(got[i]);
    };
    const auto fetch = [&](const std::string& url) -> const std::string* {
        if (const auto it = page.scripts.find(url); it != page.scripts.end()) return &it->second;
        if (total > kMaxTotalBytes) return nullptr;
        Resource got;
        bool decoded = false;
        if (auto it = ahead.find(url); it != ahead.end()) {
            got = std::move(it->second);
            decoded = true;
            ahead.erase(it);
        } else {
            got = load(url, web::sameSite(page.url, url), referrerFor(page.url, url));
        }
        if (!got.ok || got.http_status >= 400 || got.body.size() > kMaxScriptBytes) return nullptr;
        total += got.body.size();
        if (!decoded) decode(url, got);
        return &(page.scripts[url] = std::move(got.body));
    };
    {
        std::vector<std::string> wanted;
        for (const auto& [url, inline_source] : modules)
            if (!url.empty()) wanted.push_back(url);
        fetchAhead(std::move(wanted));
    }
    // Breadth first through the module graph, each level's imports fetched together.
    std::set<std::string> seen;
    size_t fetched = 0;
    size_t level_end = modules.size();
    while (!modules.empty() && fetched < kMaxModules && generation.load() == mine) {
        if (level_end == 0) {
            std::vector<std::string> wanted;
            for (const auto& [url, inline_source] : modules)
                if (!url.empty() && !seen.count(url)) wanted.push_back(url);
            if (wanted.size() > kMaxModules - fetched) wanted.resize(kMaxModules - fetched);
            fetchAhead(std::move(wanted));
            level_end = modules.size();
        }
        --level_end;
        auto [url, inline_source] = modules.front();
        modules.pop_front();
        const std::string* source = &inline_source;
        std::string base = url.empty() ? page.url : url;
        if (!url.empty()) {
            if (!seen.insert(url).second) continue;
            ++fetched;
            source = fetch(url);
            if (!source) continue;
        }
        for (const std::string& spec : web::js::moduleRequests(*source)) {
            const std::string dep = import_map.resolve(spec, base);
            if (!dep.empty() && !seen.count(dep)) modules.emplace_back(dep, std::string{});
        }
    }
}

// Text for a 2D canvas in a CSS font, through FreeType: glyph by glyph, unshaped, each
// from the first face that has it, at `scale` times its size. Its own FT_Size, so the
// faces the page's text is drawn with keep theirs.
std::optional<web::PageScript::Host::CanvasText> canvasText(const std::string& text, const std::string& font, float scale, bool render) {
    using fbx::xrender::FontFace;
    using fbx::xrender::FontManager;
    using fbx::xrender::FontStyle;
    using fbx::xrender::FontWeight;
    // The font shorthand: style and weight words, a size, maybe /line-height, families.
    float size = 10;
    FontWeight weight = FontWeight::Regular;
    FontStyle style = FontStyle::Normal;
    std::vector<std::string> families;
    {
        std::vector<std::string> words;
        std::string cur;
        char quote = 0;
        for (const char c : font) {
            if (quote) { if (c == quote) quote = 0; else cur += c; continue; }
            if (c == '"' || c == '\'') { quote = c; continue; }
            if (c == ' ' || c == ',') { if (!cur.empty()) words.push_back(cur), cur.clear(); if (c == ',') words.push_back(","); continue; }
            cur += c;
        }
        if (!cur.empty()) words.push_back(cur);
        size_t i = 0;
        for (; i < words.size(); ++i) {
            const std::string w = lowerCase(words[i]);
            if (w == "italic" || w == "oblique") style = w == "italic" ? FontStyle::Italic : FontStyle::Oblique;
            else if (w == "bold" || w == "bolder") weight = FontWeight::Bold;
            else if (w == "lighter") weight = FontWeight::Light;
            else if (w.size() == 3 && std::isdigit(static_cast<unsigned char>(w[0])) && w.substr(1) == "00") weight = static_cast<FontWeight>(std::stoi(w));
            else if (std::isdigit(static_cast<unsigned char>(w[0])) || w[0] == '.') {
                char* end = nullptr;
                const float v = std::strtof(w.c_str(), &end);
                const std::string unit = std::string(end).substr(0, std::string(end).find('/'));
                size = unit == "pt" ? v * 4 / 3 : unit == "em" || unit == "rem" ? v * 16 : unit == "%" ? v * 0.16f : v;
                ++i;
                break;
            }
        }
        std::string fam;
        for (; i < words.size(); ++i) {
            if (words[i] == ",") { if (!fam.empty()) families.push_back(fam), fam.clear(); continue; }
            if (words[i].starts_with("/")) continue;
            fam += (fam.empty() ? "" : " ") + words[i];
        }
        if (!fam.empty()) families.push_back(fam);
    }
    size = std::clamp(size, 1.0f, 512.0f);
    std::string family;
    if (!families.empty()) {
        const std::string f = lowerCase(families.front());
        family = f == "sans-serif" || f == "system-ui" || f == "-apple-system" || f == "blinkmacsystemfont" ? std::string() : families.front();
    }
    FontFace* primary = FontManager::getFace(family, weight, style);
    if (!primary || !primary->valid()) primary = FontManager::getFace("", weight, style);
    if (!primary || !primary->valid()) return std::nullopt;
    // Fallbacks: CJK text first (most pages' fonts lack it), then symbols.
    // (Korean text: the Korean font, Nanum; other CJK text the pan-CJK one.)
    FontFace* fallback = nullptr;
    const bool bold = weight >= FontWeight::SemiBold;
    const bool italic = style != FontStyle::Normal;
    if (FontManager::hasHangul(text)) fallback = FontManager::getHangulFace(bold, italic);
    if (!fallback) fallback = FontManager::getCjkFace(bold, italic);
    FontFace* symbols = FontManager::getLastResortFace();
    const uint32_t px = static_cast<uint32_t>(std::clamp(std::lround(size * scale), 1L, 1024L));

    struct Sized {
        FT_Face face = nullptr;
        FT_Size mine = nullptr, theirs = nullptr;
        ~Sized() {
            if (mine) { FT_Activate_Size(theirs); FT_Done_Size(mine); }
        }
        bool use(FT_Face f, uint32_t pixels) {
            face = f;
            theirs = f->size;
            if (FT_New_Size(f, &mine) != 0) { mine = nullptr; return false; }
            FT_Activate_Size(mine);
            return FT_Set_Pixel_Sizes(f, 0, pixels) == 0;
        }
    };
    Sized a, b, sym;
    if (!a.use(primary->ft_face_, px)) return std::nullopt;
    const bool have_fallback = fallback && fallback->valid() && fallback->ft_face_ != primary->ft_face_ && b.use(fallback->ft_face_, px);
    const bool have_symbols = symbols && symbols->valid() && symbols->ft_face_ != primary->ft_face_ &&
                              (!have_fallback || symbols->ft_face_ != fallback->ft_face_) && sym.use(symbols->ft_face_, px);
    const float ascent = static_cast<float>(primary->ft_face_->size->metrics.ascender) / 64.0f;
    const float descent = static_cast<float>(-primary->ft_face_->size->metrics.descender) / 64.0f;

    struct Glyph { std::vector<uint8_t> coverage; int w = 0, h = 0, left = 0, top = 0; float pen = 0; };
    std::vector<Glyph> glyphs;
    float pen = 0;
    FT_UInt previous = 0;
    FT_Face previous_face = nullptr;
    // UTF-8 to code points.
    for (size_t i = 0; i < text.size() && glyphs.size() < 4096;) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        const int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        uint32_t cp = n == 1 ? c : c & (0x7F >> n);
        for (int k = 1; k < n && i + k < text.size(); ++k) cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
        i += static_cast<size_t>(n);
        FT_Face face = a.face;
        FT_UInt index = FT_Get_Char_Index(face, cp);
        if (!index && have_fallback) {
            const FT_UInt other = FT_Get_Char_Index(b.face, cp);
            if (other) face = b.face, index = other;
        }
        if (!index && have_symbols) {
            const FT_UInt other = FT_Get_Char_Index(sym.face, cp);
            if (other) face = sym.face, index = other;
        }
        if (previous && face == previous_face && FT_HAS_KERNING(face)) {
            FT_Vector k;
            if (FT_Get_Kerning(face, previous, index, FT_KERNING_DEFAULT, &k) == 0) pen += static_cast<float>(k.x) / 64.0f;
        }
        if (FT_Load_Glyph(face, index, render ? FT_LOAD_RENDER : FT_LOAD_DEFAULT) != 0) continue;
        const FT_GlyphSlot slot = face->glyph;
        if (render && slot->bitmap.pixel_mode == FT_PIXEL_MODE_GRAY && slot->bitmap.width > 0) {
            Glyph g;
            g.w = static_cast<int>(slot->bitmap.width);
            g.h = static_cast<int>(slot->bitmap.rows);
            g.left = slot->bitmap_left;
            g.top = slot->bitmap_top;
            g.pen = pen;
            g.coverage.resize(static_cast<size_t>(g.w) * g.h);
            for (int row = 0; row < g.h; ++row)
                std::memcpy(&g.coverage[static_cast<size_t>(row) * g.w], slot->bitmap.buffer + static_cast<ptrdiff_t>(row) * slot->bitmap.pitch, static_cast<size_t>(g.w));
            glyphs.push_back(std::move(g));
        }
        pen += static_cast<float>(slot->advance.x) / 64.0f;
        previous = index;
        previous_face = face;
    }
    web::PageScript::Host::CanvasText out;
    out.advance = pen / scale;
    out.ascent = ascent / scale;
    out.descent = descent / scale;
    if (render) {
        web::Raster& m = out.mask;
        m.width = static_cast<uint32_t>(std::clamp(std::ceil(pen) + 2, 1.0f, 8192.0f));
        m.height = static_cast<uint32_t>(std::clamp(std::ceil(ascent + descent) + 1, 1.0f, 2048.0f));
        if (static_cast<uint64_t>(m.width) * m.height > web::kMaxRasterPixels) return out;
        m.rgba.assign(static_cast<size_t>(m.width) * m.height * 4, 0);
        for (size_t p = 0; p < m.rgba.size(); p += 4) m.rgba[p] = m.rgba[p + 1] = m.rgba[p + 2] = 255;
        for (const Glyph& g : glyphs) {
            const int ox = static_cast<int>(std::lround(g.pen)) + g.left, oy = static_cast<int>(std::lround(ascent)) - g.top;
            for (int row = 0; row < g.h; ++row) {
                const int y = oy + row;
                if (y < 0 || y >= static_cast<int>(m.height)) continue;
                for (int col = 0; col < g.w; ++col) {
                    const int x = ox + col;
                    if (x < 0 || x >= static_cast<int>(m.width)) continue;
                    uint8_t& alpha = m.rgba[(static_cast<size_t>(y) * m.width + x) * 4 + 3];
                    alpha = std::max(alpha, g.coverage[static_cast<size_t>(row) * g.w + col]);
                }
            }
        }
    }
    return out;
}

// SVG <text>s' glyphs, inline or in an image (a background's, an <img>'s): the same fonts as
// a canvas's fillText. (debian.org's banner, "The universal operating system", is text in its
// background SVG: none was drawn.)
const web::SvgTextResolver& svgTexts() {
    static const web::SvgTextResolver texts = [](const std::string& text, const std::string& font, float scale) -> std::optional<web::SvgTextRun> {
        auto got = canvasText(text, font, scale, true);
        if (!got) return std::nullopt;
        return web::SvgTextRun{std::move(got->mask), got->advance, got->ascent};
    };
    return texts;
}

std::vector<std::string> imageSources(const Page& page) {
    std::vector<std::string> out;
    const auto [view_w, view_h] = pageViewport();
    const web::css::MediaContext viewport{view_w, view_h};
    std::set<std::string> seen;
    std::vector<const web::Node*> todo{page.doc->root()};
    while (!todo.empty() && out.size() < kMaxImages) {
        const web::Node* n = todo.back();
        todo.pop_back();
        if (n->isHtml("img") && !web::loadsLazily(n))
            if (const auto src = web::imageSourceOf(n, viewport)) {
                std::string url = web::resolveUrl(page.base, *src);
                if (seen.insert(url).second) out.push_back(std::move(url));
            }
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
    }
    return out;
}

std::optional<LoadedImage> decodeImage(const std::string& url, const std::string& bytes, const std::string& type) {
    if (web::SvgImage::sniff(bytes, type, url)) {
        // Parsed here, drawn later at the size it turns out to be shown; the bitmaps it
        // holds as data: decoded now.
        const web::SvgImage::Decoder bitmap = [](const std::string& b, const std::string& t) -> std::shared_ptr<const web::Raster> {
            if (web::SvgImage::sniff(b, t, "")) return nullptr;
            const std::string ext = t.find("jpeg") != std::string::npos ? "jpg" : t.find("webp") != std::string::npos ? "webp"
                                  : t.find("gif") != std::string::npos ? "gif" : "png";
            auto image = decodeImage("file:///picture." + ext, b, t);
            if (!image || image->svg || image->width == 0) return nullptr;
            return std::make_shared<web::Raster>(web::Raster{image->width, image->height, std::move(image->pixels)});
        };
        auto svg = web::SvgImage::parse(bytes, bitmap);
        if (!svg) return std::nullopt;
        LoadedImage image;
        image.svg = std::move(svg);
        return image;
    }
    // The decoder takes a descriptor; anonymous shared memory works inside the sandbox.
    const int fd = shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return std::nullopt;
    std::optional<LoadedImage> out;
    if (::ftruncate(fd, static_cast<off_t>(bytes.size())) == 0 && !bytes.empty()) {
        void* map = ::mmap(nullptr, bytes.size(), PROT_WRITE, MAP_SHARED, fd, 0);
        if (map != MAP_FAILED) {
            std::memcpy(map, bytes.data(), bytes.size());
            ::munmap(map, bytes.size());
            LoadedImage image;
            uint32_t width = 0, height = 0;
            std::string error;
            const std::string name = web::parseUrl(url).path;
            if (decodeImageFd(fd, name, image.pixels, width, height, error) && width > 0 && height > 0 &&
                static_cast<uint64_t>(width) * height <= kMaxImagePixels) {
                image.width = width;
                image.height = height;
                image.id = nextImageId();
                out = std::move(image);
            }
        }
    }
    ::close(fd);
    return out;
}

// ── Drawing it ────────────────────────────────────────────────────────────────

class PageImages : public web::ImageSizes {
public:
    void setPage(Page* page) {
        page_ = page;
        resolved_.clear();
    }

    std::optional<std::pair<float, float>> imageSize(const std::string& src) override {
        if (const web::Node* video = web::videoOfSource(src); video && page_ && page_->video_laid_out) page_->video_laid_out(video);
        const LoadedImage* image = find(src);
        if (!image) return std::nullopt;
        if (image->svg) {
            const web::SvgSize& s = image->svg->size();
            if (s.width && s.height) return std::make_pair(*s.width, *s.height);
            if (s.width && s.ratio > 0) return std::make_pair(*s.width, *s.width / s.ratio);
            if (s.height && s.ratio > 0) return std::make_pair(*s.height * s.ratio, *s.height);
            if (s.ratio > 0) return std::nullopt;   // a shape only: see imageRatio
            return std::make_pair(300.0f, 150.0f);
        }
        return std::make_pair(static_cast<float>(image->width), static_cast<float>(image->height));
    }

    bool imageLoading(const std::string& src) override {
        if (!page_) return false;
        const std::string& url = resolved(src);
        return !page_->images.count(url) && !page_->failed_images.count(url) && page_->requested.size() < kMaxImages;
    }

    std::optional<float> imageRatio(const std::string& src) override {
        const LoadedImage* image = find(src);
        if (!image || !image->svg) return std::nullopt;
        const web::SvgSize& s = image->svg->size();
        if (s.width || s.height || s.ratio <= 0) return std::nullopt;
        return s.ratio;
    }

    const LoadedImage* find(const std::string& src) const {
        if (!page_) return nullptr;
        const auto it = page_->images.find(src.starts_with("xweb:video:") ? src : resolved(src));
        return it == page_->images.end() ? nullptr : it->second.get();
    }

private:
    // An image's address against the page's base, made once: layout asks about every
    // image each time (resolving them again was an eighth of daum.net's layouts).
    const std::string& resolved(const std::string& src) const {
        if (page_->base != resolved_base_) {
            resolved_.clear();
            resolved_base_ = page_->base;
        }
        auto it = resolved_.find(src);
        if (it == resolved_.end()) {
            if (resolved_.size() > 4096) resolved_.clear();
            it = resolved_.emplace(src, web::resolveUrl(page_->base, src)).first;
        }
        return it->second;
    }

    Page* page_ = nullptr;
    mutable std::unordered_map<std::string, std::string> resolved_;
    mutable std::string resolved_base_;
};

// The URL an <iframe srcdoc>'s page has.
constexpr const char* kSrcdoc = "about:srcdoc";
// What's said to be shown in a blank frame whose document is its page's scripts' making.
constexpr const char* kLive = "about:live";
// A new tab's page (Ctrl+T, the + button): blank, in the window's colour, the address
// field empty and ready for one.
constexpr const char* kNewTab = "about:newtab";
// What a page says in its console, its errors with their addresses, and where the person
// goes is theirs: the Browser's output is kept in the desktop's log, so none of it is
// written unless it's asked for (XWEB_PAGE_LOG=1: the tests do, or to look into a page).
bool pageLog() {
    static const bool asked = [] {
        const char* e = std::getenv("XWEB_PAGE_LOG");
        return e && *e && std::string_view(e) != "0";
    }();
    return asked;
}
std::string told(const std::string& theirs) { return pageLog() ? ": " + theirs.substr(0, 120) : std::string{}; }
std::function<void(std::string_view, const std::string&)> consoleTo(const char* whose) {
    if (!pageLog()) return nullptr;
    return [whose](std::string_view level, const std::string& text) { std::cerr << "[" << whose << " " << level << "] " << text << "\n"; };
}

constexpr std::string_view kViewSource = "view-source:";   // before a web page's address: what its server sent, as text
static Color newTabGround();   // (from the theme: see tabColours)

// The desktop's clipboard holds only text. How what was copied last here looks is kept with it,
// for pasting that same text in an editor on a page.
struct CopiedLast { std::string text, html; };
inline CopiedLast& copiedLast() { static CopiedLast c; return c; }
void toClipboard(XBusClient& bus, const std::string& text, const std::string& html = {}) {
    copiedLast() = {text, html};
    Clipboard::setString(bus, text);
}
std::string copiedHtml(const std::string& pasted) { return pasted == copiedLast().text ? copiedLast().html : std::string{}; }

class RenderWebPage : public RenderNode {
public:
    RenderWebPage() { setKeepColors(true); }   // a page's colours are the page's, in every theme

    // Told once a page, at its first layout, what fonts its text calls for.
    void onFontsWanted(std::function<void(const std::shared_ptr<Page>&, std::vector<web::WebFontFace>)> f) { on_fonts_ = std::move(f); }
    // Told after a layout what images its styles call for that haven't been asked for.
    void onImagesWanted(std::function<void(const std::shared_ptr<Page>&, std::vector<std::string>)> f) { on_images_ = std::move(f); }
    void onSheetsWanted(std::function<void(const std::shared_ptr<Page>&, std::vector<std::string>)> f) { on_sheets_ = std::move(f); }
    // An <iframe>'s page wanted: (the page, the iframe, its absolute URL).
    void onFrameWanted(std::function<void(const std::shared_ptr<Page>&, const web::Node*, std::string)> f) { on_frame_ = std::move(f); }
    // An <iframe>'s page, fetched with its stylesheets and scripts: drawn in its area.
    void setFrame(const web::Node* iframe, std::shared_ptr<Page> frame) {
        frames_[iframe].page = std::move(frame);
        frames_dirty_ = true;   // (its scripts may ask where things are before it's drawn)
        contentCame();
    }
    // What a frame wants shown now (empty: no such frame).
    [[nodiscard]] std::string frameUrl(const web::Node* iframe) const {
        const auto it = frames_.find(iframe);
        return it == frames_.end() ? std::string{} : it->second.url;
    }
    // The frames' pages there are, by their <iframe>s.
    [[nodiscard]] std::vector<std::pair<const web::Node*, std::shared_ptr<Page>>> framePages() const {
        std::vector<std::pair<const web::Node*, std::shared_ptr<Page>>> out;
        for (const auto& [n, f] : frames_)
            if (f.page) out.emplace_back(n, f.page);
        return out;
    }
    [[nodiscard]] std::shared_ptr<Page> framePage(const web::Node* iframe) const {
        const auto it = frames_.find(iframe);
        return it == frames_.end() ? nullptr : it->second.page;
    }
    // What of a page (this one, or a frame's in it) has a box and isn't hidden: Tab's stops are
    // among it. As it was last laid out.
    [[nodiscard]] std::unordered_set<const web::Node*> shownIn(const Page* p) const {
        std::unordered_set<const web::Node*> out;
        const Frame* f = p == page_.get() ? nullptr : frameFor(p);
        if (!f && p != page_.get()) return out;
        const web::StyledDocument* styles = f ? f->styles.get() : styles_.get();
        for (const web::ElementBox& b : f ? f->boxes : layout_.boxes) {
            const web::ComputedStyle* s = styles ? styles->styleOf(b.node) : nullptr;
            if (!s || !s->hidden) out.insert(b.node);
        }
        return out;
    }
    [[nodiscard]] bool holdsStops() const noexcept override { return page_ && page_->doc; }

    // The ring round what Tab came to (none: null), and the page it's in.
    void setRing(const std::shared_ptr<Page>& page, const web::Node* n) {
        if (n == ring_ && page == ring_page_.lock()) return;
        ring_ = n;
        ring_page_ = page;
        repaint();
        XApplication::requestFrame();
    }
    // Where it is on the page (with what's fixed or sticky where it is now), and its pin.
    [[nodiscard]] std::optional<std::pair<web::ElementRect, int>> placeOf(const Page* p, const web::Node* n) const {
        if (!p || !n) return std::nullopt;
        if (p == page_.get()) {
            const web::ElementBox* b = boxOf(n);
            if (!b) return std::nullopt;
            const web::Shift by = pinShift(b->pin);
            return std::pair{web::ElementRect{b->x + by.x, b->y + by.y, b->w, b->h}, b->pin};
        }
        const Frame* f = frameFor(p);
        const auto r = frameRectOf(p, n);
        if (!f || !r) return std::nullopt;
        const web::Shift by = frameShift(frameOf(p));
        return std::pair{web::ElementRect{r->x + f->x + by.x, r->y + f->y + by.y, r->w, r->h}, -1};
    }
    // The part of the page a scrolling box shows through, where it is now.
    [[nodiscard]] web::ElementRect windowOf(int pin) const {
        const web::Pin& p = *pinAt(pin);
        const web::Shift by = pinShift(p.parent);
        return {p.x + by.x, p.y + by.y, p.w, p.h};
    }
    // What of it isn't scrolled out of the boxes it's in (a frame's whole page: what's shown of it).
    [[nodiscard]] std::optional<web::ElementRect> seenOf(const Page* p, const web::Node* n) const {
        const auto at = placeOf(p, n);
        if (!at) return std::nullopt;
        web::ElementRect r = at->first;
        for (const web::Node* box = n; box; box = around(box)) {
            const int pin = scrollerPin(box);
            if (pin < 0) continue;
            const web::ElementRect in = windowOf(pin);
            const float right = std::min(r.x + r.w, in.x + in.w), bottom = std::min(r.y + r.h, in.y + in.h);
            r.x = std::max(r.x, in.x), r.y = std::max(r.y, in.y);
            r.w = right - r.x, r.h = bottom - r.y;
            if (r.w <= 0 || r.h <= 0) return std::nullopt;
        }
        return r;
    }
    // Scrolled into view, if it's out of it: in each box it's in, then on the page.
    void reveal(const Page* p, const web::Node* n) {
        revealAt(n, [&] { return placeOf(p, n); }, false);
    }
    // Where a caret in an editable box is (its text's node, and where that is now): `nearly`,
    // scrolled only as far as shows it.
    void revealAt(const web::Node* n, const std::function<std::optional<std::pair<web::ElementRect, int>>()>& place, bool nearly) {
        const bool whole = scrollerPin(n) >= 0;   // (a box itself, or a frame's page: as much as it shows)
        for (const web::Node* box = n ? around(n) : nullptr; box; box = around(box)) {
            const int pin = scrollerPin(box);
            const auto at = pin < 0 ? std::nullopt : place();
            const auto now = at ? scrolledBox(box) : std::nullopt;
            if (!now) continue;
            const web::ElementRect r = whole ? windowOf(scrollerPin(n)) : at->first, in = windowOf(pin);
            // (As little as shows it; what's larger than the box, from its start.)
            const auto by = [](float a, float size, float from, float shown) {
                if (a >= from && a + size <= from + shown) return 0.0f;
                if (size >= shown) return a < from + shown && a + size > from ? 0.0f : a - from;
                return a < from ? a - from : a + size - from - shown;
            };
            scrollBox(box, now->at.x + by(r.x, r.w, in.x, in.w), now->at.y + by(r.y, r.h, in.y, in.h));
        }
        auto at = place();
        if (!at) return;
        for (int pin = at->second; pin >= 0; pin = pinAt(pin) ? pinAt(pin)->parent : -1)
            if (!pinAt(pin) || !pinAt(pin)->scroller) return;   // (fixed or sticky: it's where it is)
        if (whole) at->first = windowOf(scrollerPin(n));
        const float view = std::max(100.0f / g_zoom, pageWindowSize().second - viewportTop());
        const float top = scrollY();
        const web::ElementRect& r = at->first;
        showAcross(r.x, r.w);
        if (r.y >= top + 8 && r.y + r.h <= top + view - 8) return;
        if (r.h >= view && r.y < top + view && r.y + r.h > top) return;   // (taller than the window, and in it)
        scrollTo(std::max(0.0f, !nearly ? r.y - view / 3 : r.y < top + 8 ? r.y - 8 : r.y + r.h + 8 - view));
    }

    [[nodiscard]] const web::Node* frameOf(const Page* page) const {
        for (const auto& [n, f] : frames_)
            if (f.page.get() == page) return n;
        return nullptr;
    }
    // The frame's page an element is in (none: not a frame's).
    [[nodiscard]] std::shared_ptr<Page> frameOwning(const web::Node* n) const {
        while (n && (n->parent || n->shadow_host)) n = n->parent ? n->parent : n->shadow_host;
        for (const auto& [iframe, f] : frames_)
            if (f.page && f.page->doc && f.page->doc->root() == n) return f.page;
        return nullptr;
    }
    // The page a frame's page is in: the page, or another frame's.
    [[nodiscard]] std::shared_ptr<Page> parentOf(const Page* p) const {
        const web::Node* iframe = frameOf(p);
        if (!iframe) return nullptr;
        if (std::shared_ptr<Page> owner = frameOwning(iframe)) return owner;
        return page_;
    }
    // Where a page's pictures are kept: a frame's with the page it's shown in.
    [[nodiscard]] Page* picturesOf(Page* p) const { return p && page_ && p != page_.get() && frameOf(p) ? page_.get() : p; }
    // What of a frame is at this point of the page, if a frame's page is shown there: the
    // frame, its page, the point in it, the element there and the link (resolved).
    struct FrameHit {
        const web::Node* iframe = nullptr;
        std::shared_ptr<Page> page;
        float x = 0, y = 0;
        web::Node* node = nullptr;
        std::string link;
    };
    // Where that is in a frame, in it or not (a drag that has left it).
    [[nodiscard]] std::optional<std::pair<float, float>> inFrame(const web::Node* iframe, float page_x, float page_y) const {
        const auto it = frames_.find(iframe);
        if (it == frames_.end()) return std::nullopt;
        const web::Shift by = frameShift(iframe);
        return std::pair{page_x - it->second.x - by.x, page_y - it->second.y - by.y};
    }
    [[nodiscard]] std::optional<FrameHit> frameAt(const web::Node* iframe, float page_x, float page_y) const {
        const auto it = frames_.find(iframe);
        if (it == frames_.end() || !it->second.page || !it->second.page->doc) return std::nullopt;
        const Frame& f = it->second;
        const web::Shift by = frameShift(iframe);
        FrameHit hit{iframe, f.page, page_x - f.x - by.x, page_y - f.y - by.y, nullptr, {}};
        const web::Shift window = pinShift(f.pin);
        if (const float wx = page_x - f.x - window.x, wy = page_y - f.y - window.y; wx < 0 || wy < 0 || wx >= f.w || wy >= f.h) return std::nullopt;
        Cuts kept;
        for (auto b = f.boxes.rbegin(); b != f.boxes.rend(); ++b)
            if (const web::Shift m = shiftIn(f, b->pin); hit.x >= b->x + m.x && hit.x < b->x + m.x + b->w && hit.y >= b->y + m.y && hit.y < b->y + m.y + b->h) {
                if (f.styles) {
                    if (const web::ComputedStyle* s = f.styles->styleOf(b->node); s && (s->hidden || s->pointer_events_none)) continue;
                    if (cutOff(b->node, *f.styles, f.boxes, hit.x, hit.y, [&](int pin) { return shiftIn(f, pin); }, kept)) continue;
                }
                hit.node = const_cast<web::Node*>(b->node);
                break;
            }
        if (!hit.node) hit.node = f.page->doc->documentElement();   // (as in nodeAt)
        for (auto l = f.links.rbegin(); l != f.links.rend(); ++l)
            if (const web::Shift m = shiftIn(f, l->pin); hit.x >= l->x + m.x && hit.x < l->x + m.x + l->w && hit.y >= l->y + m.y && hit.y < l->y + m.y + l->h) {
                hit.link = web::resolveUrl(f.page->base, l->href);
                break;
            }
        return hit;
    }
    // For a frame's script: where its elements are and how they're styled, in the frame, as
    // it was last laid out.
    [[nodiscard]] std::optional<web::ElementRect> frameRectOf(const Page* p, const web::Node* n) const {
        if (const Frame* f = frameFor(p))
            for (const web::ElementBox& b : f->boxes)
                if (b.node == n) {
                    const web::Shift m = shiftIn(*f, b.pin);
                    return web::ElementRect{b.x + m.x, b.y + m.y, b.w, b.h, b.lx + m.x, b.ly + m.y, b.lw, b.lh};
                }
        return std::nullopt;
    }
    [[nodiscard]] std::vector<web::ElementRect> frameTextRectsOf(const Page* p, const web::Node* n) const {
        std::vector<web::ElementRect> out;
        if (const Frame* f = frameFor(p))
            for (const auto& [node, r, pin] : f->texts)
                if (node == n && out.size() < 1000) {
                    const web::Shift m = shiftIn(*f, pin);
                    out.push_back(web::ElementRect{r.x + m.x, r.y + m.y, r.w, r.h});
                }
        return out;
    }
    // The pointer's shape its style gives (cursor), over an element of the page or of a frame's.
    [[nodiscard]] uint8_t cursorOf(const web::Node* n) const {
        const web::ComputedStyle* st = n && styles_ ? styles_->styleOf(n) : nullptr;
        return st ? st->cursor : uint8_t{0};
    }
    [[nodiscard]] uint8_t frameCursorOf(const Page* p, const web::Node* n) const {
        const Frame* f = frameFor(p);
        const web::ComputedStyle* st = n && f && f->styles ? f->styles->styleOf(n) : nullptr;
        return st ? st->cursor : uint8_t{0};
    }
    [[nodiscard]] web::Node* frameElementAt(const Page* p, float x, float y) const {
        const Frame* f = frameFor(p);
        if (!f) return nullptr;
        for (auto b = f->boxes.rbegin(); b != f->boxes.rend(); ++b)
            if (const web::Shift m = shiftIn(*f, b->pin); x >= b->x + m.x && x < b->x + m.x + b->w && y >= b->y + m.y && y < b->y + m.y + b->h) {
                if (f->styles)
                    if (const web::ComputedStyle* st = f->styles->styleOf(b->node); st && (st->hidden || st->pointer_events_none)) continue;
                return const_cast<web::Node*>(b->node);
            }
        const float left = pinShift(f->pin).x - pinShift(f->base).x, top = pinShift(f->pin).y - pinShift(f->base).y;   // (as it's scrolled)
        return p->doc && x >= left && y >= top && x < left + f->w && y < top + f->h ? p->doc->documentElement() : nullptr;   // (as in nodeAt)
    }
    [[nodiscard]] std::shared_ptr<const std::unordered_map<std::string, std::string>> frameComputedStyle(const Page* p, const web::Node* n) const {
        const Frame* f = frameFor(p);
        if (!f || !f->styles) return nullptr;
        return std::make_shared<const std::unordered_map<std::string, std::string>>(computedStyleOf(n, {}, f->styles.get()));
    }
    [[nodiscard]] std::optional<std::string> frameComputedValue(const Page* p, const web::Node* n, const std::string& name) const {
        const Frame* f = frameFor(p);
        if (!f || !f->styles) return std::nullopt;
        auto all = computedStyleOf(n, name, f->styles.get());
        const auto it = all.find(name);
        if (it == all.end()) return std::nullopt;
        return it->second;
    }

    // A frame's page gone on to another (a link in it followed there).
    void navigateFrame(const web::Node* iframe, const std::string& url) {
        const auto it = frames_.find(iframe);
        if (it == frames_.end() || !page_) return;
        if (popup_page_ && popup_page_ == it->second.page.get()) {   // (its list goes with it)
            popup_ = nullptr;
            popup_page_ = nullptr;
        }
        // To a place on the page it has: that's scrolled to.
        const web::Url to = web::parseUrl(url);
        if (const std::shared_ptr<Page> in = it->second.page; in && in->doc && !in->live_in && to.has_fragment && to.withoutFragment() == web::parseUrl(it->second.url).withoutFragment()) {
            it->second.url = url;
            if (in->script) (void)in->script->fragmentChanged(url);
            const std::string name = percentDecoded(to.fragment);
            if (web::setTarget(in->doc->root(), name)) {   // (:target)
                ++in->changes;
                frameChanged();
                invalidate();
            }
            std::optional<float> top;
            float left = 0;
            if (name.empty() || name == "top") top = 0;
            for (const web::ElementBox& b : it->second.boxes) {
                const std::string* id = b.node->attr("id");
                const std::string* anchor = b.node->isHtml("a") ? b.node->attr("name") : nullptr;
                if ((id && *id == name) || (anchor && *anchor == name)) {
                    top = b.y;
                    // (Across, as it is if that's in sight.)
                    const auto now = scrolledBox(in->doc->documentElement());
                    left = now && b.x >= now->at.x && b.x < now->at.x + now->w ? now->at.x : b.x;
                    break;
                }
            }
            if (top) scrollBox(in->doc->documentElement(), left, *top);
            return;
        }
        it->second.url = url;
        it->second.page.reset();
        if (on_frame_) on_frame_(page_, iframe, url);
    }

    // Its area's size, as last laid out (0: not yet).
    [[nodiscard]] std::pair<float, float> frameSize(const web::Node* iframe) const {
        const auto it = frames_.find(iframe);
        if (it == frames_.end()) return {0, 0};
        const Frame& f = it->second;
        return f.w > 0 ? std::pair<float, float>{f.w, f.h} : std::pair<float, float>{f.undrawn_w, f.undrawn_h};
    }

    void show(std::shared_ptr<Page> page) {
        popup_ = nullptr;
        page_ = std::move(page);
        frames_.clear();   // (the last page's, by nodes of its that are gone)
        // (Nothing of the last page's: its nodes are gone.)
        animator_.clear();
        slides_.clear();
        settling_.clear();
        seen_scroll_ = 0;
        container_sizes_.clear();
        styles_unbroken_ = false;
        animate_only_ = states_only_ = paint_only_ = false;
        images_.setPage(page_.get());
        rasters_.clear();
        canvas_images_.clear();   // another page's nodes
        dirty_ = true;
        unpainted_ = false;
        ++change_gen_;
        restyled_.reset();
        fonts_changed_ = page_changed_ = true;   // nothing kept from another page's styles
        layout_changes_ = {};
        laid_out_moving_.clear();
        computed_cache_.clear();
        computed_values_.clear();
    }
    // (`by_script`: the script knows what's changed, takeChanges.)
    void invalidate(bool by_script = false) {
        layout_changes_.all = true;   // (but for scriptChanged)
        if (!by_script) styles_other_ = true;
        dirty_ = true;
        ++change_gen_;
        states_only_ = false;
        animate_only_ = false;
        paint_only_ = false;
    }

    // The page's scripts have changed something (takeDirty). Only a canvas's pixels: drawn
    // again, not laid out, as a video's frame is (11st.co.kr's animated banner had its 9000
    // boxes laid out 15 times a second, to come out the same).
    void scriptChanged() {
        // (XWEB_NO_CANVAS_REPAINT=1, for debugging only: laid out for a canvas too.)
        static const bool off = std::getenv("XWEB_NO_CANVAS_REPAINT") != nullptr;
        const bool drawn = page_ && page_->script && page_->script->takeCanvasDrawn();
        if (drawn) repaint();
        if (off || !drawn || page_->script->changedElements()) {
            // (What it has changed, it says: makeStyles.)
            const bool all = layout_changes_.all;
            invalidate(true);
            layout_changes_.all = all;
        }
    }

    // A picture or a frame's page has come, or won't: laid out again, the styles as they
    // are (but what the script says has changed). Each restyled all of chosun.com's 3750
    // elements, to keep them all.
    void contentCame() {
        content_came_ = true;
        invalidate(true);
    }
    bool content_came_ = false;

    // ── Transitions and animations ──
    // (XWEB_NO_ANIMATIONS=1: none, all at their styles' own values.)
    static bool animates() {
        static const bool off = std::getenv("XWEB_NO_ANIMATIONS") != nullptr;
        return !off;
    }
    static double seconds() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    // Time has passed: what's moving moves, and the page is laid out and drawn with it.
    // What goes on for ever moves only while it can be seen. Returns in how many ms to
    // come again (none: nothing's moving).
    std::optional<double> animate() {
        if (!animates() || !styles_ || !animator_.running()) return std::nullopt;
        bool seen = animator_.finiteRunning();
        if (!seen) {
            const auto [win_w, win_h] = pageWindowSize();
            const auto shown = animator_.moving();
            const float top = viewportTop(), at = pageOffset().y_, left = -pageOffset().x_;
            const std::set<const web::Node*> nodes(shown.begin(), shown.end());
            for (const web::ElementBox& b : layout_.boxes)
                if (nodes.count(b.node) && b.y + at + b.h > top && b.y + at < win_h && b.x - left < win_w && b.x - left + b.w > 0) {
                    seen = true;
                    break;
                }
        }
        // (Things that go on for ever and aren't seen: looked at again now and then.)
        if (!seen) return 500.0;
        const double gap = std::max(16.0, 3 * last_layout_ms_) - (seconds() - animated_at_) * 1000;
        if (gap > 1) return gap;
        animated_at_ = seconds();
        bool changed = animator_.tick(*styles_, animated_at_);
        if (restyled_) animator_.cover(*restyled_);
        if (changed) {
            computed_cache_.clear();
            computed_values_.clear();
            // (Shown, whatever the scripts changed: their changes all in hidden elements
            // didn't let a page skip the layout, and drop the animation's last frame with it:
            // nodejs.org's banner, slid in, stayed laid out as it began, above the page.)
            shown_changed_ = true;
            // (Only how things are painted, since the last layout: painted again on its boxes.)
            if (!dirty_) {
                animate_only_ = true;
                paint_only_ = animator_.lastTickPaintOnly();
            } else if (animate_only_) {
                paint_only_ = paint_only_ && animator_.lastTickPaintOnly();
            }
            dirty_ = true;
            fresh_gen_ = ~0ull;
        }
        if (!animator_.running()) return std::nullopt;
        return std::max(16.0, 3 * last_layout_ms_);
    }
    std::vector<web::Animator::Event> takeAnimationEvents() { return animator_.takeEvents(); }
    // What's hovered or pressed has changed: styled again, if any rule goes by that, and
    // laid out only if a style came out different.
    void stateChanged() {
        if (!styles_ || !styles_->statesMatter()) return;
        styles_other_ = true;
        const bool only = !dirty_ || states_only_;
        invalidate();
        states_only_ = only;
    }
    // The address names this now: :target's styles, and the page laid out with them (what's
    // named may be shown by nothing else: tabs and boxes made of links alone).
    void target(const std::string& name) {
        if (!page_ || !page_->doc || !web::setTarget(page_->doc->root(), name)) return;
        invalidate();
        refresh();
    }
    // Web fonts have come: styles measured in ch are measured again, not kept. With none
    // such, the styles are as they are (each font had all of bbc.com's 2400 elements looked
    // at, and kept).
    void fontsChanged() {
        fonts_changed_ = true;
        ++fonts_epoch_;
        const bool asked = !styles_ || styles_->asksFonts() || (restyled_ && restyled_->asksFonts());
        invalidate(/*by_script=*/!asked);
    }
    [[nodiscard]] Page* page() const { return page_.get(); }
    [[nodiscard]] std::shared_ptr<Page> sharedPage() const { return page_; }

    [[nodiscard]] Size performLayout(const Constraints& c) noexcept override {
        // (In the page's pixels: the window's over the zoom.)
        const float width = (c.max_width_ < 1e6f ? c.max_width_ : 1000.0f) / g_zoom;
        int window_w = 0, window_h = 0;
        XApplication::windowSize(window_w, window_h);
        const float shown_h = window_h > 0 ? static_cast<float>(window_h) - g_bars : 800.0f;
        const float height = shown_h / g_zoom;
        // The scroll view shows the window's worth, not the page's height: it would be
        // nothing to scroll otherwise.
        if (RenderNode* scroll = parentNode()) scroll->setFixedSize(0, shown_h);
        // Laid out for a script's question since the last change: that layout stands.
        if (dirty_ && fresh_gen_ == change_gen_ && width == laid_out_width_ && height == laid_out_height_) dirty_ = false;
        if (dirty_ || width != laid_out_width_ || height != laid_out_height_) {
            dirty_ = false;
            laid_out_width_ = width;
            laid_out_height_ = height;
            const auto t0 = std::chrono::steady_clock::now();
            relayout(width, height);
            last_layout_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        }
        finishPainting();
        if (frames_dirty_) spliceAgain();
        if (zoom_scroll_ >= 0) {   // (a new zoom: the same part of the page shown)
            const float y = zoom_scroll_;
            zoom_scroll_ = -1;
            if (auto* scroll = dynamic_cast<RenderScrollView*>(parentNode())) scroll->setScrollY(y * g_zoom), scroll->setScrollX(zoom_across_ * g_zoom);
        }
        // (As wide as what's on it goes: the view shows its own width of that.)
        const Size size = c.clamp({width * g_zoom, layout_.height * g_zoom});
        return {std::max(size.width_, reach() * g_zoom), size.height_};
    }

    // XWEB_DEBUG_PERF=1: every five seconds, how many paints and layouts there were and
    // what they took (for finding where the browser's time goes).
    struct PerfLog {
        bool on = std::getenv("XWEB_DEBUG_PERF") != nullptr;
        std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
        int paints = 0, layouts = 0, repaints = 0, script_restyles = 0, script_layouts = 0, script_chains = 0, script_kept = 0, script_same = 0, styled_parts = 0, hidden_only = 0, frames_only = 0, patched = 0;
        double paint_ms = 0, layout_ms = 0, layout_style_ms = 0, script_restyle_ms = 0, script_layout_ms = 0;
        // The pages' timers, tasks and frame callbacks (with the styles and layouts they ask
        // for, script_restyle_ms and script_layout_ms, in it).
        int ticks = 0;
        double script_ms = 0;
        mutable int prints = 0;   // contentPrint: how often, and what it took
        mutable double print_ms = 0;
        // (Also from a script's questions: a long task paints nothing meanwhile.)
        void report() {
            const auto now = std::chrono::steady_clock::now();
            if (!on || now - since < std::chrono::seconds(5)) return;
            std::fprintf(stderr, "[perf] 5s: %d paints (%.0f ms), %d layouts (%.0f ms, styling %.0f; %d painted again, %d of them in place, %d hidden only, %d frames only); for scripts %d restyles (%.0f ms), %d layouts (%.0f ms; %d kept, %d same), %d chains; %d styled in part; %d prints (%.0f ms); %d script turns (%.0f ms, those restyles and layouts in it)\n",
                         paints, paint_ms, layouts, layout_ms, layout_style_ms, repaints, patched, hidden_only, frames_only, script_restyles, script_restyle_ms, script_layouts, script_layout_ms, script_kept, script_same, script_chains, styled_parts, prints, print_ms, ticks, script_ms);
            since = now;
            ticks = 0, script_ms = 0;
            paints = layouts = repaints = patched = script_restyles = script_layouts = script_chains = script_kept = script_same = styled_parts = hidden_only = frames_only = prints = 0;
            paint_ms = layout_ms = layout_style_ms = script_restyle_ms = script_layout_ms = print_ms = 0;
        }
    } perf_;
    struct Timed {
        bool on;
        double& total;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~Timed() { if (on) total += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); }
    };

    // A turn of a page's scripts, counted (XWEB_DEBUG_PERF).
    void scriptTurn(const std::function<void()>& run) {
        ++perf_.ticks;
        {
            Timed timed{perf_.on, perf_.script_ms};
            run();
        }
        perf_.report();
    }

    // The lazy images that have come near what's shown, asked for.
    // Draws come no nearer together than a frame, nor than a page that takes long to lay
    // out can afford: what its scripts change between is drawn together.
    [[nodiscard]] double drawIn() const {
        const double since = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - drawn_at_).count();
        return std::max(0.0, std::clamp(2 * last_layout_ms_, 16.0, 250.0) - since);
    }
    [[nodiscard]] bool mayDraw() const { return drawIn() <= 0.5; }
    // A frame's page changed, and nothing else: laid out and drawn again, its owner not.
    void frameChanged() { frames_dirty_ = true; }
    // Blank frames its scripts have changed: those to draw again.
    void noteFrames(Page& page) {
        if (!page.script || page.live_in) return;
        const uint64_t now = page.script->frameChanges();
        if (now != page.frames_seen) frames_dirty_ = true;
        page.frames_seen = now;
    }
    // For a question of a frame's script about its own page: laid out as it is now.
    void freshFrame(Page& page) {
        if (page.script && dirtied(&page)) frames_dirty_ = true;
        noteFrames(page);
        if (frames_dirty_) spliceAgain();
    }
    // XWEB_DEBUG_FRAMES=2: what's in each frame, and where it is.
    void dumpFrames() const {
        for (const auto& [iframe, f] : frames_) {
            std::fprintf(stderr, "[frame dump] %s at %.0f,%.0f %.0fx%.0f, %zu boxes%s\n", f.url.c_str(), f.x, f.y, f.w, f.h, f.boxes.size(),
                         !f.page ? ", no page" : f.page->live_in ? ", live" : "");
            if (f.page && f.page->doc) {
                std::string html = web::serializeDocument(*f.page->doc);
                for (size_t at = 0; (at = html.find("<script", at)) != std::string::npos;) {   // (scripts' own text left out)
                    const size_t from = html.find('>', at), to = from == std::string::npos ? from : html.find("</script", from);
                    if (to == std::string::npos) break;
                    if (to - from > 300) html.replace(from + 201, to - from - 201, "...");
                    at = from;
                }
                std::fprintf(stderr, "[frame html] %.12000s\n", html.c_str());
            }
        }
    }
    // For a script's question about what's in a blank frame of its page: that frame's page,
    // laid out as things are now (null: not in one, or it isn't shown).
    [[nodiscard]] std::shared_ptr<Page> liveFrameFor(Page& asking, const web::Node* n) {
        if (!asking.script || !asking.script->inFrame(n)) return nullptr;
        noteFrames(asking);
        if (&asking == page_.get()) {
            if (dirtied(&asking)) scriptChanged();
            const bool changed = takeUnasked();
            if (changed || layoutStale() || stale()) refreshForScript();
        }
        finishPainting();
        if (frames_dirty_) spliceAgain();
        std::shared_ptr<Page> frame = frameOwning(n);
        return frame && frame->live_in ? frame : nullptr;
    }
    // The frames as they were last laid out, in the page again.
    void freshFrames() {
        finishPainting();
        if (frames_dirty_) spliceAgain();
    }
    [[nodiscard]] bool changedSinceDrawn() const { return dirty_ || canvas_drawn_ || frames_dirty_; }

    // All that's changed since the last layout is in elements inside a display: none one,
    // by the styles it was laid out with (a hidden player's clock, ticking): nothing shown
    // can have, so nothing to lay out or draw. The changes stay the script's, for the next
    // styling. (Nor with a :has() anchored above one, by which a style can come of what's in it.)
    bool onlyHiddenChanged() {
        static const bool off = std::getenv("XWEB_NO_HIDDEN_SKIP") != nullptr;
        if (off || styles_other_ || !styles_ || !styles_unbroken_ || fonts_changed_ || page_changed_ || content_came_ ||
            !page_ || !page_->script || !keepsLayouts() || laid_out_width_ != laid_out_for_w_ || laid_out_height_ != laid_out_for_h_)
            return false;
        // (A canvas drawn on: a change that shows, though in no element's list. Its frames
        // were held to ~10 a second, drawn only when the clock's other changes came.)
        if (page_->script->takeCanvasDrawn()) canvas_drawn_ = true;
        const std::vector<const web::Node*>* changed = page_->script->onlyChangedIn();
        if (shown_changed_ || !changed) return false;
        if (hidden_checked_ > changed->size()) hidden_checked_ = 0;
        if (!allHidden(*changed, hidden_checked_, *styles_)) return false;
        hidden_checked_ = changed->size();
        return true;
    }
    // Each of `changed` from `from` on is in a display: none element (by `styles`), and no
    // :has() is anchored above it.
    static bool allHidden(const std::vector<const web::Node*>& changed, size_t from, const web::StyledDocument& styles) {
        for (size_t i = from; i < changed.size(); ++i) {
            bool hidden = false;
            for (const web::Node* a = changed[i]->parent; a && !hidden; a = a->parent) {
                if (!a->isElement() || a->ns != web::Namespace::Html) continue;
                const web::ComputedStyle* st = styles.styleOf(a);
                hidden = st && st->display == web::Display::None;
            }
            if (!hidden || styles.hasAnchorAbove(changed[i])) return false;
        }
        return true;
    }
    // The same, from a frame with only the page's timers to it: not drawn.
    bool changedOnlyHidden() {
        if (!dirty_ || states_only_ || animate_only_ || paint_only_ || !onlyHiddenChanged() || canvas_drawn_) return false;
        ++perf_.hidden_only;
        dirty_ = false;
        return true;
    }
    // Something drawn has new pixels (a video's frame): drawn again, not laid out.
    void repaint() { canvas_drawn_ = true; }

    void wantNearImages(Offset at) {
        if (layout_.lazy_images.empty() || !page_ || !on_images_) return;
        constexpr float kNear = 2000;
        const float win_h = pageWindowSize().second;
        const float bottom = win_h > 0 ? win_h : 1200;
        std::vector<std::string> wanted;
        std::vector<std::string> shown;
        const float top = viewportTop();
        std::erase_if(layout_.lazy_images, [&](const web::PageLayout::LazyImage& i) {
            const float y = i.y + at.y_;
            if (y + i.h < -kNear || y > bottom + kNear) return false;
            std::string url = web::resolveUrl(page_->base, i.src);
            // On the screen now, not just near: before the rest (yanolja.com's carousel, a
            // dozen lazy slides in a row, showed the one in view last).
            if (y + std::max(1.0f, i.h) > top && y < bottom && i.x + at.x_ + std::max(1.0f, i.w) > 0 && i.x + at.x_ < laid_out_width_) shown.push_back(url);
            if (!page_->requested.count(url)) wanted.push_back(std::move(url));
            return true;
        });
        if (!shown.empty()) {
            std::lock_guard<std::mutex> lock(page_->shown_mutex);
            for (std::string& url : shown)
                if (page_->shown_images.size() < 1024) page_->shown_images.insert(std::move(url));
        }
        if (!wanted.empty()) on_images_(page_, std::move(wanted));
    }

    void onDrawn(std::function<void()> f) { on_drawn_ = std::move(f); }
    std::function<void()> on_drawn_;
    void paintSelf(fbx::xrender::DisplayList& dl, Offset at) noexcept override {
        paintZoomed(dl, at);
        if (on_drawn_) on_drawn_();
    }
    void paintZoomed(fbx::xrender::DisplayList& dl, Offset at) noexcept {
        if (g_zoom == 1.0f) return paintPage(dl, at);
        // Zoomed: drawn where the page's pixels put it, then all of it made zoom times as
        // large (text at the larger size, so it's sharp).
        fbx::xrender::DisplayList zoomed;
        paintPage(zoomed, {at.x_ / g_zoom, at.y_ / g_zoom});
        zoomed.scaleGeometry(g_zoom);
        const auto data = zoomed.getDataBuffer();
        for (const auto& cmd : zoomed.getCommands())
            if (cmd.data_offset_ + cmd.data_size_ <= data.size())
                dl.addCommand(cmd.type_, data.subspan(cmd.data_offset_, cmd.data_size_));
    }
    // The page's width and height in its own pixels.
    [[nodiscard]] float pageWidth() const { return size_.width_ / g_zoom; }
    [[nodiscard]] float pageHeight() const { return size_.height_ / g_zoom; }
    // Where the page is in the window, in its pixels.
    [[nodiscard]] Offset pageOffset() const {
        const Offset o = getAbsoluteOffset();
        return {o.x_ / g_zoom, o.y_ / g_zoom};
    }
    // A new zoom: laid out and drawn at it, the part of the page that was at the top
    // still there.
    void zoomTo(float zoom) {
        if (zoom_scroll_ < 0) zoom_scroll_ = scrollY(), zoom_across_ = scrollX();
        g_zoom = zoom;
        computed_cache_.clear();
        computed_values_.clear();
        XApplication::requestFrame();
        invalidate();
        stale_ = true;
    }

    void paintPage(fbx::xrender::DisplayList& dl, Offset at) noexcept {
        finishPainting();
        wantNearImages(at);
        // (Not by a draw before the next may be, for a video's new frame: one after another,
        // they'd put off the scripts' animation frames for ever.)
        // (Nor by one while a script runs: that's for a video or a scroll alone, and the page's own comes yet.)
        if (!XApplication::breathing()) {
            if (drawIn() <= 0) drawn_at_ = std::chrono::steady_clock::now();
            canvas_drawn_ = false;
        }
        ++perf_.paints;
        perf_.report();
        Timed timed{perf_.on, perf_.paint_ms};
        rasters_.beginPaint(std::chrono::steady_clock::now());
        // (As far down as the window goes: a tall page's next 8000 px were drawn too,
        // most of naver.com's frame.)
        const float win_h = pageWindowSize().second;
        view_bottom_ = win_h > 0 ? std::min(win_h, kMaxWindowHeight) : kMaxWindowHeight;
        fill(dl, at.x_, at.y_, pageWidth(), pageHeight(), layout_.canvas);
        // Clips nest, but the engine only has "set" and "reset": each is set to what it
        // and its parents leave, and a pop goes back to the one before. The bottom of the
        // stack is the scroll view's own area, so a pop never uncovers the toolbar.
        std::vector<web::PaintOp> clips;
        const Offset view_at = at;   // (`at` moves with a fixed or sticky box; the screen doesn't)
        const auto applyClip = [&] {
            float l = -view_at.x_, t = -view_at.y_, r = l + laid_out_width_, b = t + kMaxWindowHeight;
            for (const auto& c : clips) {
                l = std::max(l, c.x);
                t = std::max(t, c.y);
                r = std::min(r, c.x + c.w);
                b = std::min(b, c.y + c.h);
            }
            float top = t + view_at.y_;
            const float view_top = viewportTop();
            float height = b - t;
            if (top < view_top) {
                height -= view_top - top;
                top = view_top;
            }
            fbx::shared::ScissorData sd{l + view_at.x_, top, std::max(0.0f, r - l), std::max(0.0f, height)};
            dl.addCommand(fbx::shared::CommandType::SetScissor, {reinterpret_cast<const uint8_t*>(&sd), sizeof(sd)});
        };
        // Fixed and sticky boxes: moved down by as much as the page is scrolled (or less).
        shiftPins(viewportTop() - at.y_);   // (and for what's clicked and asked about, till the next paint)
        std::vector<web::Shift> pinned;   // the shifts of the pins we're in, innermost last
        const std::vector<std::pair<size_t, int>> bars = scrollBarsAt();   // (after which op, whose)
        size_t bar = 0;
        const Offset page_at = view_at;
        if (!find_query_.empty()) {
            ensureFound();
            if (find_scroll_) scrollToFound();
        }
        size_t found = 0;   // the next of find_pieces_ to light
        checkSelection();
        size_t selected = 0;   // and of sel_pieces_
        const bool caret = caretShown();
        for (size_t i = 0; i < layout_.ops.size(); ++i) {
            const web::PaintOp& op = layout_.ops[i];
            const bool composes = sel_host_ && !composing_.empty() && sel_focus_ && sel_focus_->op == i;
            if (caret && !composes && sel_focus_ && sel_focus_->op == i) fill(dl, spotX(*sel_focus_) + at.x_, op.y + at.y_, 1, op.h, op.color);
            // Selected text: lit behind it, in Windows' selection blue.
            while (selected < sel_pieces_.size() && sel_pieces_[selected].op < i) ++selected;
            for (size_t f = selected; f < sel_pieces_.size() && sel_pieces_[f].op == i; ++f)
                fill(dl, sel_pieces_[f].x + at.x_, op.y + at.y_, sel_pieces_[f].w, op.h, web::Color{173, 214, 255, 255});
            // Found text: lit behind it, as browsers do (yellow; the current match orange).
            while (found < find_pieces_.size() && find_pieces_[found].op < i) ++found;
            for (size_t f = found; f < find_pieces_.size() && find_pieces_[f].op == i; ++f) {
                const FindPiece& p = find_pieces_[f];
                const bool current = p.match == find_current_;
                fill(dl, p.x + at.x_, op.y + at.y_, p.w, op.h, current ? web::Color{255, 150, 50, 255} : web::Color{255, 235, 59, 255});
            }
            if (op.kind == web::PaintKind::PinBegin || op.kind == web::PaintKind::PinEnd) {
                if (op.kind == web::PaintKind::PinBegin)
                    pinned.push_back(pinShift(op.pin));
                else if (!pinned.empty())
                    pinned.pop_back();
                at = page_at;
                if (!pinned.empty()) at.x_ += pinned.back().x, at.y_ += pinned.back().y;
                for (; bar < bars.size() && bars[bar].first <= i; ++bar)
                    if (bars[bar].first == i) drawScrollBars(dl, bars[bar].second, page_at);
                continue;
            }
            if (op.kind == web::PaintKind::ClipBegin) {
                clips.push_back(op);
                // (Moved with the pin it's of, which needn't be the innermost we're in.)
                const web::Shift by = op.pin == web::PaintOp::kPinHere ? web::Shift{at.x_ - page_at.x_, at.y_ - page_at.y_} : pinShift(op.pin);
                clips.back().x += by.x;
                clips.back().y += by.y;
                applyClip();
                continue;
            }
            if (op.kind == web::PaintKind::ClipEnd) {
                if (!clips.empty()) clips.pop_back();
                applyClip();
                continue;
            }
            if (op.kind == web::PaintKind::TransformBegin) {
                // Drawn as one image, where it can be: else as if untransformed.
                const size_t end = transformEnd(i);
                if (drawTransformed(dl, i, end, at, !clips.empty() && clips.back().radius > 0 ? &clips.back() : nullptr)) i = end;
                continue;
            }
            const float y = op.y + at.y_;
            if (y > view_bottom_ + kOffscreenMargin || y + op.h < -kOffscreenMargin) continue;
            switch (op.kind) {
                case web::PaintKind::Rect: fill(dl, op.x + at.x_, y, op.w, op.h, op.color, op.radius); break;
                case web::PaintKind::Text:
                    text(dl, op, op.x + at.x_, text_y_[i] + at.y_);
                    if (composes) paintComposing(dl, op, spotX(*sel_focus_) + at.x_, y, text_y_[i] + at.y_, sel_focus_->byte < op.text.size());
                    break;
                case web::PaintKind::Image: image(dl, op, op.x + at.x_, y); break;
                case web::PaintKind::Gradient: gradient(dl, op, op.x + at.x_, y); break;
                case web::PaintKind::Svg: inlineSvg(dl, op, op.x + at.x_, y); break;
                case web::PaintKind::Box: boxPaint(dl, op, op.x + at.x_, y); break;
                case web::PaintKind::Backdrop: backdrop(dl, i, at, page_at); break;
                default: break;
            }
        }
        at = page_at;
        if (!clips.empty()) {
            clips.clear();
            applyClip();
        }
        if (caret && sel_empty_) paintEmptyCaret(dl, at);
        if (const auto in = ring_page_.lock(); ring_ && in)
            if (const auto r = seenOf(in.get(), ring_)) paintRing(dl, *r, at);
        if (goesAcross()) drawScrollBars(dl, kPagePin, page_at);
        if (popup_) paintPopup(dl, at);
    }
    // The page the selection's in, and whether there's a caret to draw in it.
    [[nodiscard]] const Page* selectionPage() const {
        const auto f = frames_.find(sel_frame_);
        return f != frames_.end() ? f->second.page.get() : page_.get();
    }
    [[nodiscard]] bool caretShown() const {
        const Page* p = selectionPage();
        return sel_host_ && p && p->forms.focused == sel_host_ && (sel_empty_ || (sel_anchor_ && sel_focus_ && *sel_anchor_ == *sel_focus_));
    }
    // What's being put together, after it the caret; over what comes after, if anything does.
    void paintComposing(fbx::xrender::DisplayList& dl, const web::PaintOp& by, float x, float y, float text_y, bool over) {
        web::PaintOp t = by;
        t.kind = web::PaintKind::Text;
        t.text = composing_;
        t.gradient.reset();
        t.font.letter_spacing = 0;
        t.w = measurer_.width(t.text, t.font);
        const bool light = 0.2126f * t.color.r + 0.7152f * t.color.g + 0.0722f * t.color.b > 140;
        if (over) fill(dl, x, y, t.w + 1, t.h, light ? web::Color{50, 54, 62, 255} : web::Color{225, 232, 242, 255});
        plainText(dl, t, x, text_y);
        fill(dl, x + t.w, y, 1, t.h, t.color);
    }
    void paintEmptyCaret(fbx::xrender::DisplayList& dl, Offset at) {
        const Page* p = selectionPage();
        const auto r = seenOf(p, sel_host_);
        const Frame* f = p == page_.get() ? nullptr : frameFor(p);
        const web::StyledDocument* styles = f ? f->styles.get() : styles_.get();
        const web::ComputedStyle* st = styles ? styles->styleOf(sel_host_) : nullptr;
        if (!r || !st) return;
        const float x = st->border_width[web::Left] + st->padding[web::Left].resolve(r->w), y = st->border_width[web::Top] + st->padding[web::Top].resolve(r->w);
        const float h = std::min(st->font_size * 1.2f, r->h - y);
        if (x >= r->w || h <= 0) return;
        if (composing_.empty()) return fill(dl, r->x + at.x_ + x, r->y + at.y_ + y, 1, h, st->color);
        web::PaintOp by;
        by.h = h;
        by.color = st->color;
        by.font = {st->font_size, st->font_weight, st->italic, st->font_family, 0};
        const float top = r->y + at.y_ + y;
        paintComposing(dl, by, r->x + at.x_ + x, top, top + measurer_.ascent(by.font) - 0.8f * by.font.size, false);
    }
    // Two lines, dark and light, so it shows on any page.
    static void paintRing(fbx::xrender::DisplayList& dl, const web::ElementRect& r, Offset at) {
        const auto box = [&](float out, float line, web::Color c) {
            const float x = r.x + at.x_ - out, y = r.y + at.y_ - out, w = r.w + 2 * out, h = r.h + 2 * out;
            fill(dl, x, y, w, line, c);
            fill(dl, x, y + h - line, w, line, c);
            fill(dl, x, y + line, line, h - 2 * line, c);
            fill(dl, x + w - line, y + line, line, h - 2 * line, c);
        };
        box(4, 1, {255, 255, 255, 255});
        box(3, 2, {0x00, 0x5f, 0xcc, 255});
    }
    const web::Node* ring_ = nullptr;
    std::weak_ptr<Page> ring_page_;

    [[nodiscard]] std::string visibleText() const override { return layout_.title; }
    // The page's <title>: from its document, which a tab behind another (not laid out
    // till it's shown) has too; the laid-out one's for a page without a document.
    [[nodiscard]] std::string title() const {
        if (page_ && page_->doc)
            if (const web::Node* head = page_->doc->head()) {
                for (const web::Node* c : head->children)
                    if (c->isHtml("title")) return c->textContent();
                return {};
            }
        return layout_.title;
    }

    // ── Form controls ──

    // Whether what's at a point is cut off there by what it's in: a card past the end of its
    // row, under the map beside it, took the map's clicks (map.naver.com). `kept`: what has
    // been found of the boxes that cut, for the next at the same point.
    using Cuts = std::vector<std::pair<const web::Node*, bool>>;
    [[nodiscard]] static bool cutOff(const web::Node* node, const web::StyledDocument& styles, const std::vector<web::ElementBox>& boxes, float x, float y,
                                     const std::function<web::Shift(int)>& pin_shift, Cuts& kept) {
        using web::Position;
        const web::ComputedStyle* s = styles.styleOf(node);
        Position by = s ? s->position : Position::Static;
        for (const web::Node* n = node->parent ? node->parent : node->shadow_host; n; n = n->parent ? n->parent : n->shadow_host) {
            const web::ComputedStyle* a = n->isElement() ? styles.styleOf(n) : nullptr;
            if (!a) continue;
            // (Out of the flow, it's in the box it's positioned in; what's between doesn't cut it.)
            const bool transformed = a->linearlyTransformed() || a->transform_list;
            if (by == Position::Fixed && !transformed) continue;
            if (by == Position::Absolute && a->position == Position::Static && !transformed) continue;
            by = a->position;
            // (The root's and the body's are the window's.)
            if (!a->overflow_clip || n->isHtml("body") || n->isHtml("html")) continue;
            auto it = std::ranges::find(kept, n, &Cuts::value_type::first);
            if (it == kept.end()) {
                bool cuts = false;
                for (const web::ElementBox& b : boxes)
                    if (b.node == n) {
                        const web::Shift by = pin_shift(b.pin);
                        const float left = b.x + by.x, top = b.y + by.y;
                        cuts = x < left || x >= left + b.w || y < top || y >= top + b.h;
                        break;
                    }
                it = kept.insert(kept.end(), {n, cuts});
            }
            if (it->second) return true;
        }
        return false;
    }
    // The innermost box at a point: not what's hidden there, cut off, or lets the pointer
    // through (chosun.com's closed side menu, visibility: hidden over the whole page, took
    // every click).
    [[nodiscard]] const web::Node* boxAt(float page_x, float page_y) const {
        const web::StyledDocument* styles = restyled_ ? restyled_.get() : styles_.get();
        const auto shift = [this](int pin) { return pinShift(pin); };
        Cuts kept;
        for (auto it = layout_.boxes.rbegin(); it != layout_.boxes.rend(); ++it) {
            const web::Shift by = pinShift(it->pin);
            const float left = it->x + by.x, top = it->y + by.y;
            if (page_x < left || page_x >= left + it->w || page_y < top || page_y >= top + it->h) continue;
            if (styles) {
                if (const web::ComputedStyle* s = styles->styleOf(it->node); s && (s->hidden || s->pointer_events_none)) continue;
                if (cutOff(it->node, *styles, layout_.boxes, page_x, page_y, shift, kept)) continue;
            }
            return it->node;
        }
        return nullptr;
    }

    // The control at a point: one that's there, or what a label there labels.
    [[nodiscard]] const web::Node* controlAt(float page_x, float page_y) const {
        for (const web::Node* n = boxAt(page_x, page_y); n; n = n->parent) {
            const web::ControlKind k = web::controlKind(n);
            if (k != web::ControlKind::None && k != web::ControlKind::Hidden) return web::isDisabled(n) ? nullptr : n;
            if (n->isHtml("label")) {
                const web::Node* c = web::labelledControl(n);
                return c && !web::isDisabled(c) ? c : nullptr;
            }
            if (n->isHtml("a")) return nullptr;   // a link's own
        }
        return nullptr;
    }

    // The element a click at this point is on: the innermost box, or the link inside it.
    [[nodiscard]] web::Node* nodeAt(float page_x, float page_y) const {
        const web::Node* hit = boxAt(page_x, page_y);
        if (hit)
            if (const web::Node* a = linkIn(hit, linkAreaAt(page_x, page_y))) return const_cast<web::Node*>(a);
        // Where there's nothing (under a short page's end), the root element: a page that
        // listens for clicks anywhere hears them there too.
        if (!hit && page_ && page_->doc && page_x >= 0 && page_y >= 0 && page_x < std::max(laid_out_width_, reach())) return page_->doc->documentElement();
        return const_cast<web::Node*>(hit);
    }

    // A few computed values, for getComputedStyle.
    // Laid out again now, at the size it was: a script reading styles or boxes after
    // changing the page sees the change, as browsers recompute when asked.
    void refresh() {
        if (laid_out_width_ > 0) relayout(laid_out_width_, laid_out_height_);
    }

    // For a script's question about what's drawn (after refreshForScript): that's known.
    void paintForScript() { finishPainting(); }
    // Drawings no paint has used for a while let go: how long till there may be more.
    std::optional<double> sweepRasters() {
        const uint64_t before = rasters_.pixels();
        const auto next = rasters_.sweep(std::chrono::steady_clock::now());
        swept_pixels_ += before - rasters_.pixels();
        if (!next) {
            // The allocator gives back what's freed as it's used, and a page gone still
            // doesn't use it: so it's asked to once the last have gone, if they were much.
            // (By a thread of its own: some 9 ms on naver.com, half a frame.)
            static_assert(MALLCTL_ARENAS_ALL == 4096);
            if (swept_pixels_ > 1'000'000)
                fbx::aside([] { (void)mallctl("arena.4096.purge", nullptr, nullptr, nullptr, 0); });
            swept_pixels_ = 0;
            return std::nullopt;
        }
        return std::chrono::duration<double, std::milli>(*next).count() + 1;
    }

    // The window's another size: laid out at it, for the next frame or the first question
    // of a script told of it.
    // (In the page's pixels.)
    void resizeTo(float width, float height) {
        if (RenderNode* scroll = parentNode()) scroll->setFixedSize(0, height * g_zoom);
        if (laid_out_width_ <= 0) return;   // (nothing laid out yet)
        laid_out_width_ = width;
        laid_out_height_ = height;
        computed_cache_.clear();
        computed_values_.clear();
        invalidate();
        stale_ = true;
    }

    // For a script's question about where something is, after it changed the page: laid
    // out now, and painted at the next frame without being laid out again for it.
    void refreshForScript() {
        if (laid_out_width_ <= 0) return;
        ++perf_.script_layouts;
        perf_.report();
        script_asking_ = true;
        tree_print_.reset();
        struct Asked {
            RenderWebPage& v;
            ~Asked() {
                v.script_asking_ = false;
                v.tree_print_.reset();
            }
        } asked{*this};
        Timed timed{perf_.on, perf_.script_layout_ms};
        // What it changed came to nothing (a style set and put back, something in a part
        // that isn't shown: three in four of yanolja.com's questions): the last layout
        // still answers. (The next frame lays the page out all the same.)
        const bool same_size = laid_out_width_ == laid_out_for_w_ && laid_out_height_ == laid_out_for_h_;
        if (nothingChanged()) return;
        if (!restyled_ || restyled_gen_ != change_gen_ || restyled_w_ != laid_out_width_ || restyled_h_ != laid_out_height_) {
            std::vector<std::string> missing;
            Timed styled{perf_.on, perf_.layout_style_ms};
            restyled_ = makeStyles(laid_out_width_, laid_out_height_, missing);
            restyled_gen_ = change_gen_;
            restyled_w_ = laid_out_width_;
            restyled_h_ = laid_out_height_;
            restyled_missing_ = std::move(missing);
        }
        if (same_size && keepsLayouts() && !fonts_changed_ && styles_unbroken_ && restyled_->allKept() && restyled_missing_.empty() && (content_as_laid_out_ || (prints_taken_ && contentPrint(false) == laid_out_print_))) {
            ++perf_.script_kept;
            styles_ = std::move(restyled_);
            computed_cache_.clear();
            computed_values_.clear();
            chain_styles_.reset();
            stale_ = false;
            dirty_ = true;
            return;
        }
        relayout(laid_out_width_, laid_out_height_, /*for_script=*/true);
        dirty_ = true;
        fresh_gen_ = change_gen_;
        stale_ = false;
    }
    // The page as it was when it was last laid out, whatever was done in between: that
    // layout's styles and boxes answer a script's question.
    // (XWEB_NO_LAYOUT_KEEP=1: laid out each time, for telling whether a wrong answer came of it.)
    static bool keepsLayouts() {
        static const bool off = std::getenv("XWEB_NO_LAYOUT_KEEP") != nullptr;
        return !off;
    }
    bool nothingChanged() {
        if (!keepsLayouts()) return false;
        if (laid_out_width_ != laid_out_for_w_ || laid_out_height_ != laid_out_for_h_) return false;   // (resized)
        if (restyled_ || fonts_changed_ || !styles_ || !styles_unbroken_) return false;
        // (Style attributes have, and nothing else: styling those again is sooner done than
        // looking at everything.)
        if (!styles_other_ && page_->script && page_->script->onlyStyleAttributes() && !page_->script->onlyStyleAttributes()->empty()) return false;
        if (!prints_taken_) return false;
        if (contentPrint(true) != laid_out_full_print_) {
            ++prints_vain_;
            return false;
        }
        prints_vain_ = 0;
        ++perf_.script_same;
        chain_styles_.reset();
        computed_cache_.clear();
        computed_values_.clear();
        stale_ = false;
        dirty_ = true;   // (the next frame lays it out all the same)
        return true;
    }

    // For a script's question about styles: styled now, laid out at the next frame (or
    // question about a box), with these styles if nothing's changed by then.
    void restyleForScript() {
        if (laid_out_width_ <= 0 || !page_ || !page_->doc) return;
        ++perf_.script_restyles;
        perf_.report();
        Timed timed{perf_.on, perf_.script_restyle_ms};
        if (nothingChanged()) return;
        std::vector<std::string> missing;
        restyled_ = makeStyles(laid_out_width_, laid_out_height_, missing);
        styles_unbroken_ = styles_unbroken_ && restyled_->allKept();   // (kept from styles a layout was made with)
        computed_cache_.clear();
        computed_values_.clear();
        restyled_gen_ = change_gen_;
        stale_ = false;
        restyled_w_ = laid_out_width_;
        restyled_h_ = laid_out_height_;
        restyled_missing_ = std::move(missing);
        dirty_ = true;
    }
    // Styled since the last layout: a box asked about now needs a layout.
    [[nodiscard]] bool layoutStale() const { return restyled_ != nullptr; }
    // Whether it has changed since a script last asked, or it was last laid out, however
    // the change was found: the frame (or an image arriving) may have taken a script's
    // changes first, and the script's next question then had the layout from before them
    // (mk.co.kr's ticker measured its first line, just shown, as 0 tall: it showed nothing).
    bool takeUnasked() {
        if (asked_gen_ == change_gen_) return false;
        asked_gen_ = change_gen_;
        return true;
    }
    // Changed since, and only a chain styled for a script (styleChainForScript).
    [[nodiscard]] bool stale() const { return stale_; }

    // A script's getComputedStyle(n)[name], the page `changed` since the last question.
    // Its width and height are the used ones: those need a layout; the rest styles (its own
    // and its ancestors', when that will do).
    std::optional<std::string> computedValueForScript(const web::Node* n, const std::string& name, bool changed) {
        if (name == "width" || name == "height") {
            if (changed || layoutStale() || stale_) {
                if (auto fixed = fixedSizeForScript(n, name, changed)) return fixed;
                refreshForScript();
            }
        } else if (changed || stale_) {
            if (changed) {
                computed_cache_.clear();
                computed_values_.clear();
            }
            if (const auto it = computed_values_.find(std::make_pair(n, name)); it != computed_values_.end()) return it->second;
            // Only style attributes have changed, none of them of what it's in: as it was.
            if (const web::StyledDocument* as_was = unchangedStyles(n)) {
                stale_ = true;
                return computedValue(n, name, as_was);
            }
            if (styleChainForScript(n)) {
                stale_ = true;
                return computedValue(n, name, chain_styles_.get());
            }
            restyleForScript();
        }
        return computedValue(n, name);
    }

    // A width or height its style alone says, without laying the page out again: so many
    // px, and nothing that would stretch or shrink it (no percentages, not a table's part
    // or inline, not a flex item along its main axis that may grow or shrink). Swiper asks
    // each slide's width after setting its transform aside, a whole layout a question
    // (gsshop.com: 69 of them, 90 ms each, the page all but frozen). Null otherwise.
    std::optional<std::string> fixedSizeForScript(const web::Node* n, const std::string& name, bool changed) {
        if (!n || !n->isElement() || !n->parent || !n->parent->isElement()) return std::nullopt;
        if (changed) {
            computed_cache_.clear();
            computed_values_.clear();
        }
        const web::StyledDocument* styles = unchangedStyles(n);
        if (!styles && styleChainForScript(n)) styles = chain_styles_.get();
        if (!styles) return std::nullopt;
        const web::ComputedStyle* st = styles->styleOf(n);
        const web::ComputedStyle* ps = styles->styleOf(n->parent);
        if (!st || !ps) return std::nullopt;
        const bool width = name == "width";
        const web::Length& size = width ? st->width : st->height;
        const web::Length& lo = width ? st->min_width : st->min_height;
        const web::Length& hi = width ? st->max_width : st->max_height;
        if (size.is_auto || size.hasPercent() || lo.hasPercent() || (!hi.is_auto && hi.hasPercent())) return std::nullopt;
        using web::Display;
        const auto plain = [](Display d) {
            return d == Display::Block || d == Display::InlineBlock || d == Display::Flex || d == Display::InlineFlex ||
                   d == Display::Grid || d == Display::InlineGrid;
        };
        if (!plain(st->display) || !(plain(ps->display) || ps->display == Display::Inline)) return std::nullopt;
        if (ps->display == Display::Flex || ps->display == Display::InlineFlex) {
            const bool main = width ? !ps->flex_column : ps->flex_column;
            if (main && (st->flex_grow != 0 || st->flex_shrink != 0 || !st->flex_basis.is_auto)) return std::nullopt;
        }
        float v = size.px;
        if (!hi.is_auto) v = std::min(v, hi.px);
        if (!lo.is_auto) v = std::max(v, lo.px);
        stale_ = true;   // (a box asked for next is laid out again)
        char b[32];
        std::snprintf(b, sizeof b, "%gpx", std::max(0.0f, v));
        return std::string(b);
    }

    // One property of computedStyleOf (none: not one it gives), kept until the styles or
    // the layout change.
    std::optional<std::string> computedValue(const web::Node* n, const std::string& name, const web::StyledDocument* from = nullptr) {
        const auto key = std::make_pair(n, name);
        if (const auto it = computed_values_.find(key); it != computed_values_.end()) return it->second;
        auto values = computedStyleOf(n, name, from);
        const auto it = values.find(name);
        std::optional<std::string> value;
        if (it != values.end()) value = std::move(it->second);
        computed_values_.emplace(key, value);
        return value;
    }

    // computedStyleOf, kept per element until the styles or the layout change (each
    // place they're made anew empties it).
    std::shared_ptr<const std::unordered_map<std::string, std::string>> computedStyleShared(const web::Node* n) {
        auto& slot = computed_cache_[n];
        if (!slot) slot = std::make_shared<const std::unordered_map<std::string, std::string>>(computedStyleOf(n));
        return slot;
    }

    static std::string pxText(float v) {
        char b[32];
        std::snprintf(b, sizeof b, "%gpx", v);
        return b;
    }
    // `only`: just that property (a script's getComputedStyle reads one or two of them),
    // else all of them.
    [[nodiscard]] std::unordered_map<std::string, std::string> computedStyleOf(const web::Node* n, std::string_view only = {},
                                                                              const web::StyledDocument* from = nullptr,
                                                                              const web::ComputedStyle* pseudo = nullptr) const {
        std::unordered_map<std::string, std::string> out;
        const web::StyledDocument* current = from ? from : restyled_ ? restyled_.get() : styles_.get();
        const web::ComputedStyle* s = current ? current->styleOf(n) : nullptr;
        if (only.starts_with("::")) {
            // A ::before's or ::after's ("::before color"); an element without one's has no
            // content, and is otherwise what's inherited, near enough.
            const std::string asked(only);
            const size_t sp = only.find(' ');
            const std::string name(only.substr(sp + 1));
            const web::ComputedStyle* p = !current ? nullptr : only.starts_with("::before") ? current->beforeOf(n) : current->afterOf(n);
            if (name == "content") {
                out[asked] = !p ? std::string("none") : "\"" + p->content + "\"";
            } else if (p && (name == "width" || name == "height")) {
                const web::Length& l = name == "width" ? p->width : p->height;
                out[asked] = l.is_auto ? std::string("auto") : l.hasPercent() ? std::to_string(l.percent) + "%" : pxText(l.px);
            } else if (name.starts_with("--")) {
                out[asked] = p ? web::customPropertyText(*p, name) : s ? web::customPropertyText(*s, name) : std::string();
            } else {
                const auto values = computedStyleOf(n, name, from, p);
                if (const auto it = values.find(name); it != values.end()) out[asked] = it->second;
            }
            return out;
        }
        if (pseudo) s = pseudo;
        if (only.starts_with("--")) {
            // (What isn't shown has those it would inherit.)
            for (const web::Node* up = n; !s && up && current; up = up->parent) s = current->styleOf(up);
            if (s) out[std::string(only)] = web::customPropertyText(*s, std::string(only));
            return out;
        }
        const auto want = [only](std::string_view name) { return only.empty() || name == only; };
        // Not rendered (display: none, or inside one): every property still has a value.
        static const web::ComputedStyle kUnrendered = [] {
            web::ComputedStyle u;
            u.display = web::Display::None;
            return u;
        }();
        if (!s) s = &kUnrendered;
        static const char* kDisplay[] = {"none", "inline", "block", "inline-block", "list-item", "flow-root", "table", "inline-table",
                                         "table-caption", "table-row-group", "table-row", "table-cell", "table-column", "flex",
                                         "inline-flex", "grid", "inline-grid", "contents"};
        const auto idx = static_cast<size_t>(s->display);
        if (want("display")) out["display"] = idx < std::size(kDisplay) ? kDisplay[idx] : "block";
        const auto secs = [](float v) {
            char b[32];
            std::snprintf(b, sizeof b, "%gs", v);
            return std::string(b);
        };
        const auto joined = [](const auto& list, auto&& one) {
            std::string out;
            for (const auto& x : list) out += (out.empty() ? "" : ", ") + one(x);
            return out;
        };
        // (Scripts wait as long as these say before going on.)
        const web::TransitionList none_t(1);
        const web::TransitionList& ts = s->transitions ? *s->transitions : none_t;
        if (want("transition-duration")) out["transition-duration"] = joined(ts, [&](const auto& t) { return secs(t.duration); });
        if (want("transition-delay")) out["transition-delay"] = joined(ts, [&](const auto& t) { return secs(t.delay); });
        if (want("transition-property")) out["transition-property"] = joined(ts, [&](const auto& t) { return t.property; });
        if (want("transition")) out["transition"] = joined(ts, [&](const auto& t) { return t.property + " " + secs(t.duration) + (t.delay ? " ease " + secs(t.delay) : ""); });
        web::AnimationSpec none_a;
        none_a.name = "none";
        const web::AnimationList none_l{none_a};
        const web::AnimationList& as = s->animations ? *s->animations : none_l;
        if (want("animation-name")) out["animation-name"] = joined(as, [](const auto& a) { return a.name; });
        if (want("animation-duration")) out["animation-duration"] = joined(as, [&](const auto& a) { return secs(a.duration); });
        if (want("animation-delay")) out["animation-delay"] = joined(as, [&](const auto& a) { return secs(a.delay); });
        if (want("animation-iteration-count"))
            out["animation-iteration-count"] = joined(as, [](const auto& a) { return std::isinf(a.iterations) ? std::string("infinite") : std::to_string(static_cast<int>(a.iterations)); });
        if (want("visibility")) out["visibility"] = s->hidden ? "hidden" : "visible";
        if (want("cursor")) out["cursor"] = web::kCursorNames[s->cursor];
        if (want("pointer-events")) out["pointer-events"] = s->pointer_events_none ? "none" : "auto";
        static const char* kPosition[] = {"static", "relative", "absolute", "fixed"};
        if (want("position")) out["position"] = s->sticky ? "sticky" : kPosition[static_cast<size_t>(s->position)];
        const auto rgb = [](web::Color c) {
            if (c.a == 255) return "rgb(" + std::to_string(c.r) + ", " + std::to_string(c.g) + ", " + std::to_string(c.b) + ")";
            char a[16];
            std::snprintf(a, sizeof a, "%g", c.a / 255.0);
            return "rgba(" + std::to_string(c.r) + ", " + std::to_string(c.g) + ", " + std::to_string(c.b) + ", " + a + ")";
        };
        if (want("color")) out["color"] = rgb(s->color);
        if (want("background-color")) out["background-color"] = rgb(s->background);
        const auto px = [](float v) {
            char b[32];
            std::snprintf(b, sizeof b, "%gpx", v);
            return std::string(b);
        };
        if (want("font-size")) out["font-size"] = px(s->font_size);
        if (want("font-weight")) out["font-weight"] = std::to_string(s->font_weight);
        if (want("font-family")) out["font-family"] = s->font_family;
        if (want("background-image")) {
            // Its layers as CSS says them (a page tests `!== "none"`, or reads the URL).
            std::string v;
            if (s->background_layers)
                for (const web::BackgroundImage& i : s->background_layers->images) {
                    if (!v.empty()) v += ", ";
                    if (i.gradient) {
                        std::string g = i.gradient->repeating ? "repeating-" : "";
                        g += i.gradient->kind == web::Gradient::Kind::Radial ? "radial" : i.gradient->kind == web::Gradient::Kind::Conic ? "conic" : "linear";
                        g += "-gradient(";
                        for (size_t k = 0; k < i.gradient->stops.size(); ++k)
                            if (!i.gradient->stops[k].hint) g += (k ? ", " : "") + rgb(i.gradient->stops[k].color);
                        v += g + ")";
                    } else if (!i.url.empty()) {
                        v += "url(\"" + i.url + "\")";
                    } else {
                        v += "none";
                    }
                }
            out["background-image"] = v.empty() ? "none" : v;
        }
        // And the rest of each layer, as browsers give them (they were their initial values
        // whatever the page said: weather.go.kr's icons read back as repeat at 0% 0%).
        {
            const web::BackgroundLayers none_layers;
            const web::BackgroundLayers& L = s->background_layers ? *s->background_layers : none_layers;
            const size_t n = std::max<size_t>(1, L.images.size());
            const auto each = [&](auto one) {
                std::string v;
                for (size_t k = 0; k < n; ++k) v += (k ? ", " : "") + one(k);
                return v;
            };
            const auto pct = [&](const web::Length& l) {
                if (l.hasPercent() && l.px == 0) {
                    char b[32];
                    std::snprintf(b, sizeof b, "%g%%", l.percent);
                    return std::string(b);
                }
                return px(l.px);
            };
            static const char* kBox[] = {"border-box", "padding-box", "content-box"};
            if (want("background-size"))
                out["background-size"] = each([&](size_t k) {
                    const web::BackgroundSize& z = L.sizes[k % L.sizes.size()];
                    if (z.kind == web::BackgroundSize::Kind::Cover) return std::string("cover");
                    if (z.kind == web::BackgroundSize::Kind::Contain) return std::string("contain");
                    const std::string w = z.width.is_auto ? "auto" : pct(z.width);
                    return z.height.is_auto ? w : w + " " + pct(z.height);
                });
            if (want("background-position"))
                out["background-position"] = each([&](size_t k) {
                    const auto& at = L.positions[k % L.positions.size()];
                    return pct(at.first) + " " + pct(at.second);
                });
            if (want("background-repeat"))
                out["background-repeat"] = each([&](size_t k) {
                    const auto [x, y] = L.repeats[k % L.repeats.size()];
                    return std::string(x && y ? "repeat" : x ? "repeat-x" : y ? "repeat-y" : "no-repeat");
                });
            if (want("background-origin"))
                out["background-origin"] = each([&](size_t k) { return std::string(kBox[static_cast<size_t>(L.origins[k % L.origins.size()])]); });
            if (want("background-clip"))
                out["background-clip"] = each([&](size_t k) { return std::string(kBox[static_cast<size_t>(L.clips[k % L.clips.size()])]); });
        }
        if (want("opacity")) out["opacity"] = std::to_string(s->opacity).substr(0, 4);
        if (want("z-index")) out["z-index"] = s->z_set ? std::to_string(s->z_index) : std::string("auto");
        // As browsers give it: none, or the matrix it comes to (carousels read their track's
        // to know where it is).
        if (want("transform")) {
            if (!s->transform_list) {
                out["transform"] = "none";
            } else {
                const web::ElementBox* b = boxOf(n);
                // (Of the box as drawn: one with a transform of its own is off by it, as its
            // offsetWidth is here.)
            const float bw = b ? b->w : 0, bh = b ? b->h : 0;
                const float tx = s->transform_shift[0].resolve(bw), ty = s->transform_shift[1].resolve(bh);
                const auto num = [](float v) {
                    char t[32];
                    std::snprintf(t, sizeof t, "%g", std::fabs(v) < 1e-6f ? 0.0f : v);
                    return std::string(t);
                };
                const float* m = s->transform_linear;
                out["transform"] = "matrix(" + num(m[0]) + ", " + num(m[1]) + ", " + num(m[2]) + ", " + num(m[3]) + ", " + num(tx) + ", " + num(ty) + ")";
            }
        }
        // Lengths as specified: px, or the percentage when that's what was said.
        const auto len = [&px](const web::Length& l) {
            if (l.is_auto) return std::string("auto");
            if (l.percent != 0 && l.px == 0 && !l.expr) {
                char b[32];
                std::snprintf(b, sizeof b, "%g%%", l.percent);
                return std::string(b);
            }
            // A percentage and pixels: as calc() says them (it was the pixels alone: donga.com's
            // max-width: calc((100% + 3rem) / 12 * 8.71) read as 21.775px).
            if (l.percent != 0 && !l.expr) {
                char b[64];
                std::snprintf(b, sizeof b, "calc(%g%% %c %gpx)", l.percent, l.px < 0 ? '-' : '+', std::abs(l.px));
                return std::string(b);
            }
            return px(l.px);
        };
        static const char* kSide[] = {"top", "right", "bottom", "left"};
        static const char* kBorderStyle[] = {"none", "hidden", "solid", "dashed", "dotted", "double", "groove", "ridge", "inset", "outset"};
        for (int i = 0; i < 4; ++i) {
            out[std::string("margin-") + kSide[i]] = s->margin[i].is_auto ? std::string("0px") : len(s->margin[i]);
            out[std::string("padding-") + kSide[i]] = len(s->padding[i]);
            out[std::string("border-") + kSide[i] + "-width"] = px(s->border_width[i]);
            out[std::string("border-") + kSide[i] + "-style"] = kBorderStyle[static_cast<size_t>(s->border_style[i])];
            out[std::string("border-") + kSide[i] + "-color"] = rgb(s->border_color[i]);
            out[kSide[i]] = len(s->offset[i]);
        }
        if (want("box-sizing")) out["box-sizing"] = s->border_box ? "border-box" : "content-box";
        if (want("object-fit")) {
            static const char* kFit[] = {"fill", "contain", "cover", "none", "scale-down"};
            out["object-fit"] = kFit[static_cast<size_t>(s->object_fit)];
        }
        if (want("object-position")) out["object-position"] = len(s->object_x) + " " + len(s->object_y);
        if (want("float")) out["float"] = s->float_side == web::Float::Left ? "left" : s->float_side == web::Float::Right ? "right" : "none";
        {
            const char* const across = s->scrolls_x ? "auto" : s->overflow_clip ? "hidden" : "visible";
            const char* const down = s->scrolls_y ? "auto" : s->overflow_clip ? "hidden" : "visible";
            if (want("overflow")) out["overflow"] = across == down || std::string_view(across) == down ? across : std::string(across) + " " + down;
            if (want("overflow-x")) out["overflow-x"] = across;
            if (want("overflow-y")) out["overflow-y"] = down;
            if (want("scroll-snap-type")) {
                using Snap = web::ComputedStyle::Snap;
                const Snap x = s->snap_type[0], y = s->snap_type[1], any = x != Snap::None ? x : y;
                out["scroll-snap-type"] = any == Snap::None ? "none" : std::string(x == Snap::None ? "y" : y == Snap::None ? "x" : "both") + (any == Snap::Always ? " mandatory" : "");
            }
            if (want("scroll-snap-align")) {
                static constexpr const char* kTo[] = {"none", "start", "center", "end"};
                const std::string x = kTo[static_cast<size_t>(s->snap_align[0])], y = kTo[static_cast<size_t>(s->snap_align[1])];
                out["scroll-snap-align"] = x == y ? y : y + " " + x;
            }
            if (want("scroll-behavior")) out["scroll-behavior"] = s->scroll_smooth ? "smooth" : "auto";
        }
        // (A number's line height is that many font sizes, in px.)
        if (want("line-height"))
            out["line-height"] = s->line_height_factor > 0 ? px(s->line_height_factor * s->font_size) : s->line_height > 0 ? px(s->line_height) : std::string("normal");
        if (want("-webkit-line-clamp")) out["-webkit-line-clamp"] = s->line_clamp > 0 ? std::to_string(s->line_clamp) : std::string("none");
        if (want("-webkit-box-orient")) out["-webkit-box-orient"] = s->box_orient_vertical ? "vertical" : "horizontal";
        if (want("min-width")) out["min-width"] = len(s->min_width);
        if (want("min-height")) out["min-height"] = len(s->min_height);
        if (want("max-width")) out["max-width"] = s->max_width.is_auto ? std::string("none") : len(s->max_width);
        if (want("max-height")) out["max-height"] = s->max_height.is_auto ? std::string("none") : len(s->max_height);
        static const char* kWhiteSpace[] = {"normal", "pre", "nowrap", "pre-wrap", "pre-line"};
        if (want("white-space")) out["white-space"] = kWhiteSpace[static_cast<size_t>(s->white_space)];
        static const char* kTextAlign[] = {"start", "right", "center"};
        static const char* kLastLine[] = {"auto", "start", "end", "left", "right", "center", "justify"};
        if (want("text-align-last")) out["text-align-last"] = kLastLine[static_cast<size_t>(s->last_line)];
        if (want("hyphens")) out["hyphens"] = s->hyphens_none ? "none" : "manual";
        if (want("scrollbar-width")) out["scrollbar-width"] = s->scrollbar_none ? "none" : "auto";
        if (want("word-spacing")) out["word-spacing"] = px(s->word_spacing);
        static const char* kOverflowWrap[] = {"normal", "break-word", "anywhere"};
        for (const char* name : {"overflow-wrap", "word-wrap"})
            if (want(name)) out[name] = kOverflowWrap[static_cast<size_t>(s->overflow_wrap)];
        if (want("image-rendering")) out["image-rendering"] = s->pixelated ? "pixelated" : "auto";
        if (want("empty-cells")) out["empty-cells"] = s->hides_empty_cells ? "hide" : "show";
        if (want("user-select")) out["user-select"] = s->unselectable ? "none" : "auto";
        if (want("text-align")) out["text-align"] = s->justify ? "justify" : kTextAlign[static_cast<size_t>(s->text_align)];
        static const char* kTransform[] = {"none", "uppercase", "lowercase", "capitalize"};
        if (want("text-transform")) out["text-transform"] = kTransform[static_cast<size_t>(s->text_transform)];
        static const char* kListStyle[] = {"none", "disc", "circle", "square", "decimal", "lower-alpha", "upper-alpha",
                                           "lower-roman", "upper-roman", "disclosure-closed", "disclosure-open"};
        if (want("list-style-type")) out["list-style-type"] = kListStyle[static_cast<size_t>(s->list_style)];
        if (want("text-indent")) out["text-indent"] = s->text_indent.is_auto ? std::string("0px") : len(s->text_indent);
        if (want("font-style")) out["font-style"] = s->italic ? "italic" : "normal";
        {
            static const char* kCorner[] = {"border-top-left-radius", "border-top-right-radius", "border-bottom-right-radius", "border-bottom-left-radius"};
            for (size_t i = 0; i < 4; ++i)
                if (want(kCorner[i])) {
                    const std::string across = len(s->radius[i][0]), down = len(s->radius[i][1]);
                    out[kCorner[i]] = across == down ? across : across + " " + down;
                }
        }
        if (want("letter-spacing")) out["letter-spacing"] = s->letter_spacing == 0 ? std::string("normal") : px(s->letter_spacing);
        if (want("column-gap")) out["column-gap"] = s->column_gap == 0 ? std::string("normal") : px(s->column_gap);
        if (want("row-gap")) out["row-gap"] = s->row_gap == 0 ? std::string("normal") : px(s->row_gap);
        if (want("gap")) out["gap"] = (s->row_gap == 0 ? std::string("normal") : px(s->row_gap)) + (s->row_gap == s->column_gap ? std::string() : " " + (s->column_gap == 0 ? std::string("normal") : px(s->column_gap)));
        if (want("flex-direction")) out["flex-direction"] = std::string(s->flex_column ? "column" : "row") + (s->flex_reverse ? "-reverse" : "");
        if (want("flex-wrap")) out["flex-wrap"] = s->flex_wrap ? "wrap" : "nowrap";
        static const char* kAlign[] = {"normal", "flex-start", "flex-end", "center", "stretch", "baseline", "space-between", "space-around", "space-evenly"};
        if (want("justify-content")) out["justify-content"] = kAlign[static_cast<size_t>(s->justify_content)];
        if (want("align-items")) out["align-items"] = s->align_items == web::FlexAlign::Auto ? "normal" : kAlign[static_cast<size_t>(s->align_items)];
        if (want("align-self")) out["align-self"] = s->align_self == web::FlexAlign::Auto ? "auto" : kAlign[static_cast<size_t>(s->align_self)];
        const auto num = [](float v) {
            char b[32];
            std::snprintf(b, sizeof b, "%g", v);
            return std::string(b);
        };
        if (want("flex-grow")) out["flex-grow"] = num(s->flex_grow);
        if (want("flex-shrink")) out["flex-shrink"] = num(s->flex_shrink);
        if (want("flex-basis")) out["flex-basis"] = len(s->flex_basis);
        // In px, as browsers give it: its percentages are of the border box.
        if (want("transform-origin")) {
            const web::ElementBox* b = boxStyledBy(n, current);
            const float bw = b ? b->w : 0, bh = b ? b->h : 0;
            out["transform-origin"] = px(s->transform_origin[0].resolve(bw)) + " " + px(s->transform_origin[1].resolve(bh));
        }
        if (const web::ElementBox* b = want("width") || want("height") ? boxStyledBy(n, current) : nullptr) {
            // The used size: its content box, unless it sizes its border box (as laid out,
            // the transforms it's in aside).
            float w = b->lw >= 0 ? b->lw : b->w, h = b->lh >= 0 ? b->lh : b->h;
            if (!s->border_box) {
                for (int i : {1, 3}) w -= s->border_width[i] + (s->padding[i].hasPercent() ? 0 : s->padding[i].px);
                for (int i : {0, 2}) h -= s->border_width[i] + (s->padding[i].hasPercent() ? 0 : s->padding[i].px);
            }
            if (want("width")) out["width"] = px(std::max(0.0f, w));
            if (want("height")) out["height"] = px(std::max(0.0f, h));
        } else if (want("width") || want("height")) {
            if (want("width")) out["width"] = "auto";
            if (want("height")) out["height"] = "auto";
        }
        return out;
    }

    // How far what's in a fixed, sticky or scrolling box is moved, as the page was last drawn
    // (or a box in it scrolled since).
    std::vector<web::Shift> pin_shift_, frame_pin_shift_;
    [[nodiscard]] web::Shift pinShift(int pin) const {
        const std::vector<web::Shift>& in = pin >= kFramePins ? frame_pin_shift_ : pin_shift_;
        const size_t i = static_cast<size_t>(pin >= kFramePins ? pin - kFramePins : pin);
        return pin >= 0 && i < in.size() ? in[i] : web::Shift{};
    }
    // The page's pins are numbered as its layout has them; its frames' (what in them moves by
    // itself: their scrolling boxes, and what sticks in those) from here on, as they were last
    // put in, where they are on the page.
    static constexpr int kFramePins = 1 << 24;
    std::vector<web::Pin> frame_pins_;
    [[nodiscard]] const web::Pin* pinAt(int pin) const {
        const std::vector<web::Pin>& in = pin >= kFramePins ? frame_pins_ : layout_.pins;
        const size_t i = static_cast<size_t>(pin >= kFramePins ? pin - kFramePins : pin);
        return pin >= 0 && i < in.size() ? &in[i] : nullptr;
    }
    // Every scrolling box there is, the last first.
    [[nodiscard]] std::vector<int> scrollers() const {
        std::vector<int> out;
        for (size_t i = frame_pins_.size(); i-- > 0;)
            if (frame_pins_[i].scroller) out.push_back(kFramePins + static_cast<int>(i));
        for (size_t i = layout_.pins.size(); i-- > 0;)
            if (layout_.pins[i].scroller) out.push_back(static_cast<int>(i));
        return out;
    }

    // ── Boxes that scroll by themselves (overflow: auto) ──
    //
    // How far each is scrolled, by its element: kept while the page has it as one.
    std::unordered_map<const web::Node*, web::Shift> scrolled_;
    float shifted_at_ = 0;   // the page's own scrolling, as pin_shift_ has it
    void shiftPins(float page_top) {
        shifted_at_ = page_top;
        const auto scrolled = [this](const web::Node* n) {
            const auto it = scrolled_.find(n);
            return it == scrolled_.end() ? web::Shift{} : it->second;
        };
        if (frame_pins_.empty()) {
            pin_shift_ = web::pinShifts(layout_.pins, page_top, scrolled, -pageOffset().x_);
            frame_pin_shift_.clear();
            return;
        }
        std::vector<web::Pin> all = layout_.pins;
        const size_t own = all.size();
        all.insert(all.end(), frame_pins_.begin(), frame_pins_.end());
        for (size_t i = own; i < all.size(); ++i)
            if (all[i].parent >= kFramePins) all[i].parent = all[i].parent - kFramePins + static_cast<int>(own);
        pin_shift_ = web::pinShifts(all, page_top, scrolled, -pageOffset().x_);
        frame_pin_shift_.assign(pin_shift_.begin() + static_cast<std::ptrdiff_t>(own), pin_shift_.end());
        pin_shift_.resize(own);
    }
    [[nodiscard]] int scrollerPin(const web::Node* n) const {
        for (size_t i = 0; n && i < layout_.pins.size(); ++i)
            if (layout_.pins[i].scroller == n) return static_cast<int>(i);
        for (size_t i = 0; n && i < frame_pins_.size(); ++i)
            if (frame_pins_[i].scroller == n) return kFramePins + static_cast<int>(i);
        return -1;
    }
    // What an element is in: a frame's page, its <iframe>.
    [[nodiscard]] const web::Node* around(const web::Node* n) const {
        if (n->parent) return n->parent;
        if (n->shadow_host) return n->shadow_host;
        const std::shared_ptr<Page> in = frameOwning(n);
        return in ? frameOf(in.get()) : nullptr;
    }
    // The innermost element there, in a frame too.
    [[nodiscard]] const web::Node* deepestAt(float x, float y) const {
        const web::Node* n = boxAt(x, y);
        for (int depth = 0; n && n->isHtml("iframe") && depth < 4; ++depth) {
            const auto in = frameAt(n, x, y);
            if (!in || !in->node) break;
            n = in->node;
        }
        return n;
    }
    struct Scrolled { web::Shift at; float content_w, content_h, w, h; };
    [[nodiscard]] std::optional<Scrolled> scrolledBox(const web::Node* n) const {
        const int i = scrollerPin(n);
        if (i < 0) return std::nullopt;
        const web::Pin& p = *pinAt(i);
        const auto it = scrolled_.find(n);
        const web::Shift by = it == scrolled_.end() ? web::Shift{} : it->second;
        return Scrolled{{std::clamp(by.x, 0.0f, p.maxLeft()), std::clamp(by.y, 0.0f, p.maxTop())}, p.content_w, p.content_h, p.w, p.h};
    }
    // And as a script's told of it.
    [[nodiscard]] std::optional<web::PageScript::Host::ScrolledBox> scrolledFor(const web::Node* n) const {
        const auto b = scrolledBox(n);
        if (!b) return std::nullopt;
        return web::PageScript::Host::ScrolledBox{b->at.x, b->at.y, b->content_w, b->content_h};
    }
    // By a script: at once, or sliding there (and not where it was sliding to). One that hides
    // what it's no room for (overflow: hidden, a row of pictures with its own buttons) is
    // laid out to scroll from the first time on: most never are.
    void scrollByScript(const web::Node* n, float left, float top, bool smooth) {
        std::erase_if(slides_, [n](const Slide& s) { return s.box == n; });
        if (scrollerPin(n) < 0 && !((left > 0 || top > 0) && layOutToSlide(n))) return;
        const auto now = scrolledBox(n);
        if (!now) return;
        std::erase_if(settling_, [n](const Settle& s) { return s.box == n; });
        const web::Shift to = snapped(n, {std::clamp(left, 0.0f, std::max(0.0f, now->content_w - now->w)), std::clamp(top, 0.0f, std::max(0.0f, now->content_h - now->h))});
        if (!smooth || !animates()) {
            (void)scrollBox(n, to.x, to.y);
        } else if (!(to == now->at)) {
            slides_.push_back({n, now->at, to, now->at, seconds()});
            XApplication::requestFrame();
        }
    }
    bool layOutToSlide(const web::Node* n) {
        const std::shared_ptr<Page> in = frameOwning(n);
        const std::shared_ptr<Page>& whose = in ? in : page_;
        const Frame* f = in ? frameFor(in.get()) : nullptr;
        const web::StyledDocument* styles = in ? (f ? f->styles.get() : nullptr) : styles_.get();
        const web::ComputedStyle* st = styles ? styles->styleOf(n) : nullptr;
        if (!whose || !st || !st->overflow_clip || laid_out_width_ <= 0 || !whose->forms.slid.insert(n).second) return false;
        if (in) {
            ++in->changes;
            frames_dirty_ = true;
            spliceAgain();
        } else {
            layout_state_.reset();
            contentCame();
            relayout(laid_out_width_, laid_out_height_);
            fresh_gen_ = change_gen_;
            finishPainting();
            if (frames_dirty_) spliceAgain();
        }
        return scrollerPin(n) >= 0;
    }
    // ── Snapping (scroll-snap-type): a row that comes to rest at one of its pictures ──
    //
    // Where scrolling `n` to `to` ends: at what in it says it's to be stopped at, the nearest
    // there. `from`, for the user's: having gone on from there, not back to it.
    [[nodiscard]] web::Shift snapped(const web::Node* n, web::Shift to, const web::Shift* from = nullptr) const {
        using Snap = web::ComputedStyle::Snap;
        using To = web::ComputedStyle::SnapTo;
        const int id = scrollerPin(n);
        const bool page = id < 0 && isPages(n);
        if (id < 0 && !page) return to;
        const std::shared_ptr<Page> in = frameOwning(n);
        const Frame* f = in ? frameFor(in.get()) : nullptr;
        const web::StyledDocument* styles = in ? (f ? f->styles.get() : nullptr) : styles_.get();
        const web::ComputedStyle* own = styles ? styles->styleOf(n) : nullptr;
        if (!own || (own->snap_type[0] == Snap::None && own->snap_type[1] == Snap::None)) return to;
        web::Pin whole;   // (the page itself: from section to section)
        if (page)
            if (const auto now = placeNow(n)) whole.w = now->w, whole.h = now->h, whole.content_w = now->w, whole.content_h = now->content_h;
        const web::Pin& p = page ? whole : *pinAt(id);
        const float page_x = f ? f->x : 0, page_y = f ? f->y : 0;
        struct Best { float at = 0, off = std::numeric_limits<float>::infinity(); bool free = false; } best[2];
        for (const web::ElementBox& b : f ? f->boxes : layout_.boxes) {
            int pin = b.pin;
            while (pin >= 0 && pinAt(pin) && !pinAt(pin)->scroller && !pinAt(pin)->fixed) pin = pinAt(pin)->parent;
            if (pin != (page ? -1 : id)) continue;
            const web::ComputedStyle* s = styles->styleOf(b.node);
            if (!s || (s->snap_align[0] == To::None && s->snap_align[1] == To::None)) continue;
            for (const int way : {0, 1}) {
                if (own->snap_type[way] == Snap::None || s->snap_align[way] == To::None) continue;
                const int before = way == 0 ? 3 : 0, after = way == 0 ? 1 : 2;   // (left and right; top and bottom)
                const float start = (way == 0 ? b.x + page_x - p.x : b.y + page_y - p.y) - s->scroll_margin[before];
                const float size = (way == 0 ? b.w : b.h) + s->scroll_margin[before] + s->scroll_margin[after];
                const float shown = (way == 0 ? p.w : p.h) - own->scroll_padding[before] - own->scroll_padding[after];
                const float most = way == 0 ? p.maxLeft() : p.maxTop(), want = way == 0 ? to.x : to.y;
                const float first = start - own->scroll_padding[before], last = first + size - shown;
                if (size > shown + 1 && want > first && want < last) best[way].free = true;   // (larger than the box: anywhere in it)
                const float at = std::clamp(s->snap_align[way] == To::Start ? first : s->snap_align[way] == To::End ? last : (first + last) / 2, 0.0f, most);
                if (from) {
                    const float was = way == 0 ? from->x : from->y;
                    if ((want > was + 0.5f && at <= was + 0.5f) || (want < was - 0.5f && at >= was - 0.5f)) continue;
                }
                if (const float off = std::abs(at - want); off < best[way].off) best[way].at = at, best[way].off = off;
            }
        }
        // (None further on, and it's to rest at one: the nearest, back.)
        if (from && ((own->snap_type[0] == Snap::Always && std::isinf(best[0].off)) || (own->snap_type[1] == Snap::Always && std::isinf(best[1].off)))) {
            const web::Shift any = snapped(n, to);
            for (const int way : {0, 1})
                if (own->snap_type[way] == Snap::Always && std::isinf(best[way].off)) best[way].at = way == 0 ? any.x : any.y, best[way].off = 0;
        }
        const auto end = [&](int way, float want, float shown) {
            const Best& b = best[way];
            if (b.free || std::isinf(b.off) || (own->snap_type[way] == Snap::Near && b.off > shown * 0.3f)) return want;
            return b.at;
        };
        return {end(0, to.x, p.w), end(1, to.y, p.h)};
    }
    // The page's root, when it's the page that scrolls; and where that, or a box, is now.
    [[nodiscard]] bool isPages(const web::Node* n) const { return n && page_ && page_->doc && n == page_->doc->documentElement(); }
    [[nodiscard]] std::optional<Scrolled> placeNow(const web::Node* n) const {
        if (!isPages(n)) return scrolledBox(n);
        const auto* view = dynamic_cast<const RenderScrollView*>(const_cast<RenderWebPage*>(this)->parentNode());
        if (!view) return std::nullopt;
        const float w = laid_out_width_, h = view->getSize().height_ / g_zoom;
        return Scrolled{{view->getScrollX() / g_zoom, view->getScrollY() / g_zoom}, std::max(w, reach()), h + std::max(0.0f, view->maxScroll()) / g_zoom, w, h};
    }
    void moveTo(const web::Node* n, web::Shift to) {
        if (!isPages(n)) {
            (void)scrollBox(n, to.x, to.y);
            return;
        }
        scrollTo(to.y);
        scrollAcross(to.x);
        XApplication::requestFrame();
    }
    // By a script: where that ends, if the page stops at its sections.
    void scrollPageByScript(float x, float y) {
        const web::Node* root = page_ && page_->doc ? page_->doc->documentElement() : nullptr;
        std::erase_if(slides_, [root](const Slide& s) { return s.box == root; });
        std::erase_if(settling_, [root](const Settle& s) { return s.box == root; });
        if (const auto now = root ? placeNow(root) : std::nullopt) {
            const web::Shift to{std::clamp(x, 0.0f, std::max(0.0f, now->content_w - now->w)), std::clamp(y, 0.0f, std::max(0.0f, now->content_h - now->h))}, end = snapped(root, to);
            if (!(end == to)) x = end.x, y = end.y;
        }
        scrollTo(y);
        scrollAcross(x);
    }
    // Once a frame: the page scrolled since by the user (the wheel, its bar: the window's own).
    void followPageScroll() {
        const float y = scrollY(), was = std::exchange(seen_scroll_, y), x = scrollX(), was_x = std::exchange(seen_across_, x);
        const auto* view = dynamic_cast<const RenderScrollView*>(parentNode());
        const bool held = view && view->barHeld(), let_go = std::exchange(bar_held_, held) && !held;
        const web::Node* root = page_ && page_->doc ? page_->doc->documentElement() : nullptr;
        if (!root) return;
        if (y != was || x != was_x) settleSoon(root, {was_x, was});
        // (While its bar's held it's where that puts it, however long; let go of, it settles.)
        if (held) std::erase_if(slides_, [root](const Slide& s) { return s.box == root; });
        if (held || let_go)
            for (Settle& s : settling_)
                if (s.box == root) s.due = held ? seconds() + 1e6 : 0;
    }
    bool bar_held_ = false;
    float seen_across_ = 0;
    float seen_scroll_ = 0;   // where the page was then, or was put
    // Scrolled by the user, from `from`: once that's stopped for a moment (or its bar is let
    // go of), it slides on to where it's to rest.
    struct Settle { const web::Node* box = nullptr; web::Shift from; double due = 0; };
    std::vector<Settle> settling_;   // (their boxes only compared)
    void settleSoon(const web::Node* n, web::Shift from, double in = 0.15) {
        const web::ComputedStyle* own = nullptr;
        if (const std::shared_ptr<Page> page = frameOwning(n)) {
            if (const Frame* f = frameFor(page.get()); f && f->styles) own = f->styles->styleOf(n);
        } else if (styles_) {
            own = styles_->styleOf(n);
        }
        if (!own || (own->snap_type[0] == web::ComputedStyle::Snap::None && own->snap_type[1] == web::ComputedStyle::Snap::None)) return;
        const auto it = std::ranges::find(settling_, n, &Settle::box);
        if (it != settling_.end()) it->due = seconds() + in;
        else settling_.push_back({n, from, seconds() + in});
        XApplication::requestFrame();
    }
    void letGoOfBar() {
        for (Settle& s : settling_) s.due = 0;
        XApplication::requestFrame();
    }
    void slideTo(const web::Node* n, web::Shift to) {
        const auto now = placeNow(n);
        if (!now || to == now->at) return;
        std::erase_if(slides_, [n](const Slide& s) { return s.box == n; });
        if (animates()) slides_.push_back({n, now->at, to, now->at, seconds()});
        else moveTo(n, to);
        XApplication::requestFrame();
    }
    // Those that have stopped. In how many ms to look again (none: nothing's to settle).
    std::optional<double> settle() {
        for (size_t i = 0; i < settling_.size();) {
            const Settle s = settling_[i];
            if (seconds() < s.due) {
                ++i;
                continue;
            }
            settling_.erase(settling_.begin() + static_cast<std::ptrdiff_t>(i));
            if (const auto now = placeNow(s.box)) slideTo(s.box, snapped(s.box, now->at, &s.from));
        }
        double due = std::numeric_limits<double>::infinity();
        for (const Settle& s : settling_) due = std::min(due, s.due);
        if (std::isinf(due)) return std::nullopt;
        return std::max(1.0, (due - seconds()) * 1000);
    }
    // Those sliding, a step on: quick at first, slowing to where they stop. True: more to come.
    // (One that's been scrolled otherwise since, by the wheel, is left where that put it.)
    bool slideOn() {
        constexpr double kFor = 0.35;
        for (size_t i = 0; i < slides_.size();) {
            const Slide s = slides_[i];
            const auto now = placeNow(s.box);
            const double t = std::min(1.0, (seconds() - s.began) / kFor), left = 1 - t;
            if (!now || std::abs(now->at.x - s.at.x) > 0.5f || std::abs(now->at.y - s.at.y) > 0.5f) {
                slides_.erase(slides_.begin() + static_cast<std::ptrdiff_t>(i));
                continue;
            }
            const float done = static_cast<float>(1 - left * left * left);
            const web::Shift to = t >= 1 ? s.to : web::Shift{s.from.x + (s.to.x - s.from.x) * done, s.from.y + (s.to.y - s.from.y) * done};
            slides_[i].at = to;
            if (t >= 1) slides_.erase(slides_.begin() + static_cast<std::ptrdiff_t>(i));
            else ++i;
            moveTo(s.box, to);
        }
        return !slides_.empty();
    }
    struct Slide { const web::Node* box = nullptr; web::Shift from, to, at; double began = 0; };
    std::vector<Slide> slides_;   // (their boxes only compared: they may be gone)
    // Scrolled to there, as far as it goes. False: it was there already (or isn't one).
    bool scrollBox(const web::Node* n, float left, float top) {
        const auto now = scrolledBox(n);
        if (!now) return false;
        const web::Shift to{std::clamp(left, 0.0f, std::max(0.0f, now->content_w - now->w)), std::clamp(top, 0.0f, std::max(0.0f, now->content_h - now->h))};
        if (to == now->at) return false;
        scrolled_[n] = to;
        shiftPins(shifted_at_);
        repaint();
        XApplication::requestFrame();
        const std::shared_ptr<Page> in = frameOwning(n);
        if (const std::shared_ptr<Page>& whose = in ? in : page_; whose && whose->script) whose->script->boxScrolled(n);
        return true;
    }
    // Turned `dx`, `dy` over what's at `n`: the innermost box around it that can still go that
    // way goes. False: none can, and the page itself does.
    bool wheelBoxes(const web::Node* n, float dx, float dy) {
        for (; n && !(layout_.pins.empty() && frame_pins_.empty()); n = around(n)) {
            const int i = scrollerPin(n);
            if (i < 0) continue;
            const web::Pin& p = *pinAt(i);
            const auto now = scrolledBox(n);
            if (scrollBox(n, now->at.x + (p.across ? dx : 0), now->at.y + (p.down ? dy : 0))) {
                settleSoon(n, now->at);
                return true;
            }
        }
        // (The page across; at its edge too: it isn't then to go down instead. Down is the window's.)
        if (dx == 0 || !goesAcross()) return false;
        scrollAcross(scrollX() + dx);
        XApplication::requestFrame();
        return true;
    }
    // What `n` is in, itself the first, out through its frames: what the keys may scroll.
    [[nodiscard]] std::vector<const web::Node*> outFrom(const web::Node* n) const {
        std::vector<const web::Node*> out;
        for (; n; n = around(n)) out.push_back(n);
        return out;
    }
    [[nodiscard]] bool scrollsByKey(const web::Node* n) const {
        const int i = scrollerPin(n);
        if (i < 0) return false;
        const web::Pin& p = *pinAt(i);
        return (p.down && p.maxTop() > 0) || (p.across && p.maxLeft() > 0);
    }
    static constexpr float kLine = 40;   // an arrow key's step
    // A key that scrolls (Space: a page on, or `back`): the first of `from` that can still go that
    // way goes, or else the page. Those of `from` are only compared: they may be gone.
    bool keyBoxes(const std::vector<const web::Node*>& from, int key, bool back) {
        constexpr int kSpace = 57, kHome = 102, kUp = 103, kPageUp = 104, kLeft = 105, kRight = 106, kEnd = 107, kDown = 108, kPageDown = 109;
        if (key == kSpace) key = back ? kPageUp : kPageDown;
        for (const web::Node* n : from) {
            const int i = scrollerPin(n);
            const auto now = i < 0 ? std::nullopt : scrolledBox(n);
            if (!now) continue;
            const web::Pin& p = *pinAt(i);
            const float page = std::max(now->h * 0.8f, now->h - kLine);   // (the last lines stay in sight)
            const auto sliding = std::ranges::find(slides_, n, &Slide::box);   // (a key again: on from where it's going)
            const web::Shift was = sliding != slides_.end() ? sliding->to : now->at;
            float x = was.x, y = was.y;
            switch (key) {
                case kUp: y -= kLine; break;
                case kDown: y += kLine; break;
                case kLeft: x -= kLine; break;
                case kRight: x += kLine; break;
                case kPageUp: y -= page; break;
                case kPageDown: y += page; break;
                case kHome: y = 0; break;
                case kEnd: y = p.maxTop(); break;
                default: return false;
            }
            const web::Shift want{p.across ? std::clamp(x, 0.0f, p.maxLeft()) : was.x, p.down ? std::clamp(y, 0.0f, p.maxTop()) : was.y};
            if (want == was) continue;
            // (One that snaps: to the next there is that way, not a step and back.)
            const web::Shift to = snapped(n, want, &was);
            if (to == was) continue;
            if (!(to == want) || sliding != slides_.end()) {
                slideTo(n, to);
                return true;
            }
            if (scrollBox(n, want.x, want.y)) return true;
        }
        auto* view = dynamic_cast<RenderScrollView*>(parentNode());
        const bool sideways = key == kLeft || key == kRight;
        if (!view || (sideways && !goesAcross())) return false;
        // The page, from section to section.
        if (const web::Node* root = page_ && page_->doc ? page_->doc->documentElement() : nullptr)
            if (const auto now = placeNow(root)) {
                const auto sliding = std::ranges::find(slides_, root, &Slide::box);
                const web::Shift was = sliding != slides_.end() ? sliding->to : now->at;
                const float page = std::max(now->h * 0.8f, now->h - kLine), most = now->content_h - now->h;
                const float y = key == kUp ? was.y - kLine : key == kDown ? was.y + kLine : key == kPageUp ? was.y - page : key == kPageDown ? was.y + page : key == kHome ? 0 : most;
                const float x = !sideways ? was.x : std::clamp(was.x + (key == kLeft ? -kLine : kLine), 0.0f, std::max(0.0f, now->content_w - now->w));
                const web::Shift want{x, std::clamp(sideways ? was.y : y, 0.0f, std::max(0.0f, most))}, to = snapped(root, want, &was);
                if (!(to == want) || (sliding != slides_.end() && !(want == was))) {
                    slideTo(root, to);
                    return !(to == was);
                }
            }
        if (sideways) {
            const float was = scrollX();
            scrollAcross(was + (key == kLeft ? -kLine : kLine));
            if (scrollX() == was) return false;
        } else if (key == kUp || key == kDown) {
            const float was = view->getScrollY();
            view->setScrollY(std::clamp(was + (key == kUp ? -kLine : kLine) * g_zoom, 0.0f, std::max(0.0f, view->maxScroll())));
            view->applyScroll();
            if (view->getScrollY() == was) return false;
        } else if (!fbx::xkit::scrollByKey(*view, key)) {
            return false;
        }
        XApplication::requestFrame();
        return true;
    }
    // How far a frame's page is moved, with what the frame's in and as it's scrolled in it; and
    // what's in it, by a pin, on that page.
    [[nodiscard]] web::Shift shiftIn(const auto& f, int pin) const {
        const web::Shift all = pinShift(pin), its = pinShift(f.base);
        return {all.x - its.x, all.y - its.y};
    }
    [[nodiscard]] web::Shift frameShift(const web::Node* iframe) const {
        const auto f = frames_.find(iframe);
        return f != frames_.end() ? pinShift(f->second.base) : web::Shift{};
    }
    // Those the layout has no more are forgotten (their nodes may be gone).
    void keepScrolled() {
        std::erase_if(scrolled_, [this](const auto& at) { return scrollerPin(at.first) < 0; });
        shiftPins(shifted_at_);
    }

    // A scrolling box's bars: a thumb over its right and its bottom edge, if there's more of it.
    // Under the pointer or held it's wider, as every window's (GrowingBar). Only the thumb is
    // the bar's: beside it, what's in the page there (a dialog's ✕) can be pressed.
    struct BarDrag { const web::Node* box = nullptr; bool down = true; float from = 0, was = 0; };
    struct BoxBar { const web::Node* box = nullptr; bool down = true; GrowingBar bar; };
    static constexpr float kBarGrab = RenderScrollView::kBarZone;
    [[nodiscard]] bool overBar(Offset at) const noexcept override { return !openPopup() && barAt(at.x_ / g_zoom, at.y_ / g_zoom).has_value(); }
    void pointAtBar(const Offset* at) noexcept override {
        const auto on = at ? barAt(at->x_ / g_zoom, at->y_ / g_zoom) : std::nullopt;
        bool other = false;
        for (BoxBar& b : box_bars_) {
            const bool is = on && b.box == on->box && b.down == on->down;
            if (std::exchange(b.bar.pointed, is) != is) other = true;
        }
        if (on && !look(on->box, on->down)) { box_bars_.push_back({on->box, on->down, {.pointed = true}}); other = true; }
        if (other) growBars(shared_from_this());
    }
    void holdBar(const BarDrag& d, bool held) {
        for (BoxBar& b : box_bars_) if (b.box == d.box && b.down == d.down) b.bar.held = held;
        if (held && !look(d.box, d.down)) box_bars_.push_back({d.box, d.down, {.held = true}});
        growBars(shared_from_this());
    }
    bool growBarsBy(float ms) noexcept override {
        bool more = false;
        for (BoxBar& b : box_bars_) if (b.bar.grow(ms)) more = true;
        std::erase_if(box_bars_, [](const BoxBar& b) { return !b.bar.pointed && !b.bar.held && b.bar.wide <= 0; });
        return more;
    }
    // (The box's node is only compared: it may be gone.)
    [[nodiscard]] const GrowingBar* look(const web::Node* box, bool down) const {
        for (const BoxBar& b : box_bars_) if (b.box == box && b.down == down) return &b.bar;
        return nullptr;
    }
    std::vector<BoxBar> box_bars_;                               // those that aren't thin
    static constexpr float kBar = 8, kBarMargin = 2;
    // The page's own, along the window's bottom (that down its side is the scroll view's). In the
    // page's pixels, as the others: it goes with the window as the page is scrolled.
    static constexpr int kPagePin = -2;
    [[nodiscard]] std::optional<web::ElementRect> pageThumb(float across = kBar) const {
        const auto* view = dynamic_cast<const RenderScrollView*>(parentNode());
        if (!view || !goesAcross()) return std::nullopt;
        const float most = reach() - laid_out_width_, h = view->getSize().height_ / g_zoom;
        const float length = laid_out_width_ - (view->maxScroll() > 0 ? kBarGrab / g_zoom : 0);
        if (length < 24 || h < 2 * kBar) return std::nullopt;
        const float thumb = std::clamp(length * laid_out_width_ / reach(), 20.0f, length), at = view->getScrollX() / g_zoom;
        return web::ElementRect{at + (length - thumb) * std::min(1.0f, at / most), view->getScrollY() / g_zoom + h - across, thumb, across};
    }
    [[nodiscard]] std::optional<web::ElementRect> thumbOf(int pin, bool down, float across = kBar) const {
        if (pin == kPagePin) return down ? std::nullopt : pageThumb(across);
        const web::Pin& p = *pinAt(pin);
        const auto now = p.scroller ? scrolledBox(p.scroller) : std::nullopt;
        if (!now || !(down ? p.down && p.bar_down && p.maxTop() > 0 : p.across && p.bar_across && p.maxLeft() > 0)) return std::nullopt;
        const float length = down ? p.h : p.w, all = down ? p.content_h : p.content_w;
        if (length < 24 || (down ? p.w : p.h) < 2 * kBar) return std::nullopt;
        const float thumb = std::clamp(length * length / all, 20.0f, length);
        const float along = (length - thumb) * (down ? now->at.y / p.maxTop() : now->at.x / p.maxLeft());
        const web::Shift by = pinShift(p.parent);
        return down ? web::ElementRect{p.x + p.w - across + by.x, p.y + along + by.y, across, thumb}
                    : web::ElementRect{p.x + along + by.x, p.y + p.h - across + by.y, thumb, across};
    }
    // After which op each one's are drawn: the last of what's in it.
    [[nodiscard]] std::vector<std::pair<size_t, int>> scrollBarsAt() const {
        std::vector<std::pair<size_t, int>> out;
        std::unordered_map<int, size_t> last;
        for (const int id : scrollers())
            if (pinAt(id)->maxTop() > 0 || pinAt(id)->maxLeft() > 0) last[id] = 0;
        if (last.empty()) return out;
        std::vector<int> in;
        for (size_t i = 0; i < layout_.ops.size(); ++i) {
            const web::PaintOp& op = layout_.ops[i];
            if (op.kind == web::PaintKind::PinBegin) in.push_back(op.pin);
            else if (op.kind == web::PaintKind::PinEnd && !in.empty()) {
                if (const auto it = last.find(in.back()); it != last.end()) it->second = i;
                in.pop_back();
            }
        }
        for (const auto& [id, at] : last)
            if (at) out.emplace_back(at, id);
        std::ranges::sort(out);
        return out;
    }
    void drawScrollBars(fbx::xrender::DisplayList& dl, int pin, Offset page_at) {
        for (const bool down : {true, false})
        {
            const GrowingBar* const it = look(pin == kPagePin ? page_->doc->documentElement() : pinAt(pin)->scroller, down);
            const GrowingBar bar = it ? *it : GrowingBar{};
            const float thick = bar.width();
            if (const auto t = thumbOf(pin, down, thick + kBarMargin)) {
                const web::Color c{110, 110, 110, static_cast<uint8_t>(bar.held ? 215 : 150 + 35 * bar.wide)};
                if (down) fill(dl, t->x + page_at.x_, t->y + kBarMargin + page_at.y_, thick, t->h - 2 * kBarMargin, c, thick / 2);
                else fill(dl, t->x + kBarMargin + page_at.x_, t->y + page_at.y_, t->w - 2 * kBarMargin, thick, c, thick / 2);
            }
        }
    }
    // The bar pressed at a point, and moved with the pointer from there.
    [[nodiscard]] std::optional<BarDrag> barAt(float x, float y) const {
        // (The page's: from where in the window it was pressed.)
        if (const auto t = pageThumb(kBarGrab / g_zoom); t && x >= t->x && x < t->x + t->w && y >= t->y && y < t->y + t->h)
            return BarDrag{page_->doc->documentElement(), false, x - scrollX(), scrollX()};
        for (const int id : scrollers())
            for (const bool down : {true, false})
                if (const auto t = thumbOf(id, down, kBarGrab); t && x >= t->x && x < t->x + t->w && y >= t->y && y < t->y + t->h) {
                    // (Not one that's covered, or scrolled out of the box it's in.)
                    const web::Node* const box = pinAt(id)->scroller;
                    const web::Node* over = deepestAt(x, y);
                    while (over && over != box) over = around(over);
                    if (!over) continue;
                    const auto now = scrolledBox(box);
                    return BarDrag{box, down, down ? y : x, down ? now->at.y : now->at.x};
                }
        return std::nullopt;
    }
    void dragBar(const BarDrag& d, float x, float y) {
        if (isPages(d.box)) {
            const auto t = pageThumb();
            const auto* view = dynamic_cast<const RenderScrollView*>(parentNode());
            const float room = t ? laid_out_width_ - (view->maxScroll() > 0 ? kBarGrab / g_zoom : 0) - t->w : 0;
            if (room <= 0) return;
            const web::Shift was{scrollX(), scrollY()};
            scrollAcross(d.was + (x - scrollX() - d.from) * (reach() - laid_out_width_) / room);
            settleSoon(d.box, was, 1e6);   // (not till it's let go of)
            XApplication::requestFrame();
            return;
        }
        const int i = scrollerPin(d.box);
        if (i < 0) return;
        const web::Pin& p = *pinAt(i);
        const auto t = thumbOf(i, d.down);
        const auto now = scrolledBox(d.box);
        if (!t || !now) return;
        const float room = d.down ? p.h - t->h : p.w - t->w;
        if (room <= 0) return;
        const float to = d.was + ((d.down ? y : x) - d.from) * (d.down ? p.maxTop() : p.maxLeft()) / room;
        settleSoon(d.box, now->at, 1e6);   // (not till it's let go of)
        if (d.down) scrollBox(d.box, now->at.x, to);
        else scrollBox(d.box, to, now->at.y);
    }

    // A text node's runs as last laid out, each where it's shown (moved with its pin).
    [[nodiscard]] std::vector<web::ElementRect> textRectsOf(const web::Node* n) const {
        std::vector<web::ElementRect> out;
        std::vector<int> pins;
        for (const web::PaintOp& op : layout_.ops) {
            if (op.kind == web::PaintKind::PinBegin) pins.push_back(op.pin);
            else if (op.kind == web::PaintKind::PinEnd && !pins.empty()) pins.pop_back();
            else if (op.kind == web::PaintKind::Text && op.node == n && out.size() < 1000)
                {
                const web::Shift by = pinShift(pins.empty() ? -1 : pins.back());
                out.push_back(web::ElementRect{op.x + by.x, op.y + by.y, op.w, op.h});
            }
        }
        return out;
    }

    // An element's box in the layout these styles were for: a frame's, or the page's.
    [[nodiscard]] const web::ElementBox* boxStyledBy(const web::Node* n, const web::StyledDocument* styles) const {
        if (styles && styles != styles_.get() && styles != restyled_.get())
            for (const auto& [iframe, f] : frames_)
                if (f.styles.get() == styles) {
                    for (const web::ElementBox& b : f.boxes)
                        if (b.node == n) return &b;
                    return nullptr;
                }
        return boxOf(n);
    }
    [[nodiscard]] const web::ElementBox* boxOf(const web::Node* n) const {
        // (By a list made once a layout: pages ask of hundreds after each.)
        const std::vector<web::ElementBox>& boxes = layout_.boxes;
        if (box_at_gen_ != layout_gen_ || box_at_of_ != boxes.data() || box_at_size_ != boxes.size()) {
            box_at_.clear();
            box_at_.reserve(boxes.size());
            for (size_t i = 0; i < boxes.size(); ++i) box_at_.try_emplace(boxes[i].node, i);
            box_at_gen_ = layout_gen_;
            box_at_of_ = boxes.data();
            box_at_size_ = boxes.size();
        }
        const auto it = box_at_.find(n);
        return it == box_at_.end() ? nullptr : &boxes[it->second];
    }
    // What the boxes that cut off what's in them leave to be seen of `node`, on the page: those
    // from it out to `root` (that one too; null: all of them). As cutOff has it. (What's in a
    // slot goes by its own parents: boxes round the slot, in the shadow tree, aren't asked.)
    [[nodiscard]] std::optional<web::ElementRect> clipOf(const web::Node* node, const web::Node* root) const {
        using web::Position;
        if (!styles_) return std::nullopt;
        const web::ComputedStyle* s = styles_->styleOf(node);
        Position by = s ? s->position : Position::Static;
        std::optional<web::ElementRect> left;
        for (const web::Node* n = node == root ? nullptr : node->parent ? node->parent : node->shadow_host; n; n = n->parent ? n->parent : n->shadow_host) {
            const web::ComputedStyle* a = n->isElement() ? styles_->styleOf(n) : nullptr;
            const bool last = n == root;
            if (a) {
                const bool transformed = a->linearlyTransformed() || a->transform_list;
                const bool past = !transformed && (by == Position::Fixed || (by == Position::Absolute && a->position == Position::Static));
                if (!past) {
                    by = a->position;
                    if (a->overflow_clip && !n->isHtml("body") && !n->isHtml("html"))
                        if (const web::ElementBox* b = boxOf(n)) {
                            const web::Shift to = pinShift(b->pin);
                            const float x = b->x + to.x, y = b->y + to.y;
                            if (!left) {
                                left = web::ElementRect{x, y, b->w, b->h};
                            } else {   // (nothing in both: less than no size, on purpose; none at all would be touching, which is in view)
                                const float r = std::min(left->x + left->w, x + b->w), d = std::min(left->y + left->h, y + b->h);
                                left->x = std::max(left->x, x);
                                left->y = std::max(left->y, y);
                                left->w = r - left->x;
                                left->h = d - left->y;
                            }
                        }
                }
            }
            if (last) break;
        }
        return left;
    }

    // Where in a field's text a click at this x falls: the nearest character boundary.
    // Where in a field a point is (a byte offset into its value): in a text area, on the
    // line it's level with (with no page_y, the first).
    [[nodiscard]] size_t caretAt(const web::Node* control, float page_x, float page_y = -1e9f) {
        const web::ElementBox* b = boxOf(control);
        const web::ComputedStyle* st = styles_ ? styles_->styleOf(control) : nullptr;
        if (!b || !st || !page_) return 0;
        const std::string value = page_->forms.value(control);
        const web::FontSpec font = fontFor(*st);
        const float x0 = b->x + st->border_width[web::Left] + st->padding[web::Left].resolve(0);
        size_t line_start = 0;
        if (web::controlKind(control) == web::ControlKind::TextArea && page_y > -1e8f) {
            const float y0 = b->y + st->border_width[web::Top] + st->padding[web::Top].resolve(0);
            const float line_h = st->line_height_factor > 0 || st->line_height > 0
                ? st->usedLineHeight() : measurer_.ascent(font) + measurer_.descent(font) + measurer_.lineGap(font);
            for (int line = line_h > 0 ? static_cast<int>((page_y - y0) / line_h) : 0; line > 0; --line) {
                const size_t nl = value.find('\n', line_start);
                if (nl == std::string::npos) break;
                line_start = nl + 1;
            }
        }
        const std::string_view rest = std::string_view(value).substr(line_start);
        return line_start + caretInLine(rest, page_x - x0, font);
    }
    [[nodiscard]] size_t caretInLine(std::string_view value, float dx, const web::FontSpec& font) {
        size_t best = 0;
        float best_d = std::abs(dx);
        for (size_t i = 0; i < value.size();) {
            const size_t j = fbx::xkit::detail::charAfter(value, i);
            if (value[i] == '\n') break;
            const float d = std::abs(dx - measurer_.width(value.substr(0, j), font));
            if (d < best_d) {
                best_d = d;
                best = j;
            }
            i = j;
        }
        return best;
    }

    // The caret of a text area a line up (-1) or down (1), as near as can be to `x` along it
    // (below 0: where it is now, which `x` then says). Past the first line its start, past the last its end.
    [[nodiscard]] size_t caretByLine(const Page* p, const web::Node* control, const std::string& value, size_t caret, int by, float& x) {
        const Frame* f = p == page_.get() ? nullptr : frameFor(p);
        const web::StyledDocument* styles = f ? f->styles.get() : styles_.get();
        const web::ComputedStyle* st = styles ? styles->styleOf(control) : nullptr;
        if (!st) return caret;
        const web::FontSpec font = fontFor(*st);
        caret = std::min(caret, value.size());
        const size_t before = caret ? value.rfind('\n', caret - 1) : std::string::npos;
        const size_t start = before == std::string::npos ? 0 : before + 1;
        if (x < 0) x = measurer_.width(value.substr(start, caret - start), font);
        size_t to = 0;
        if (by < 0) {
            if (!start) return 0;
            const size_t above = start > 1 ? value.rfind('\n', start - 2) : std::string::npos;
            to = above == std::string::npos ? 0 : above + 1;
        } else {
            const size_t end = value.find('\n', caret);
            if (end == std::string::npos) return value.size();
            to = end + 1;
        }
        return to + caretInLine(std::string_view(value).substr(to), x, font);
    }

    // About where the caret is in the window: x, the top of its line, its height. (On a
    // text area's first line; a field in a frame, or not laid out: the page's corner.)
    [[nodiscard]] std::array<float, 3> caretBox(const web::Node* control, const std::string& value, size_t caret) {
        const Offset at = getAbsoluteOffset();
        const web::ElementBox* b = boxOf(control);
        const web::ComputedStyle* st = styles_ ? styles_->styleOf(control) : nullptr;
        if (!b || !st) return {at.x_, g_bars, 16.0f};
        const std::string_view line = std::string_view(value).substr(0, std::min(caret, value.find('\n')));
        const float x = b->x + st->border_width[web::Left] + st->padding[web::Left].resolve(0) + measurer_.width(line, fontFor(*st));
        return {at.x_ + std::min(x, b->x + b->w) * g_zoom, at.y_ + b->y * g_zoom, b->h * g_zoom};
    }

    // The list a <select> opens, drawn over the page.
    void openSelect(const web::Node* select, Page* owner = nullptr) {
        popup_ = select;
        popup_page_ = owner ? owner : page_.get();
        popup_highlight_ = popup_page_ ? popup_page_->forms.selected(select) : -1;
        popup_first_ = std::max(0, popup_highlight_ - kPopupRows + 1);
        dirty_paint_ = true;
    }
    void closeSelect() { popup_ = nullptr; }
    // The page whose <select> the open list is (a frame's, or the page).
    [[nodiscard]] Page* popupPage() const { return popup_page_ ? popup_page_ : page_.get(); }
    [[nodiscard]] const web::Node* openPopup() const { return popup_; }
    // Which option a point is on, or -1; -2 if it's not on the list at all.
    [[nodiscard]] int popupRowAt(float page_x, float page_y) const {
        const PopupGeometry g = popupGeometry();
        if (!g.rows || page_x < g.x || page_x >= g.x + g.w || page_y < g.y || page_y >= g.y + g.h) return -2;
        const int row = static_cast<int>((page_y - g.y) / g.row_h);
        return row < g.rows ? popup_first_ + row : -1;
    }
    void movePopupHighlight(int delta) {
        if (!popup_) return;
        const int count = static_cast<int>(web::optionsOf(popup_).size());
        if (count == 0) return;
        popup_highlight_ = std::clamp(popup_highlight_ + delta, 0, count - 1);
        if (popup_highlight_ < popup_first_) popup_first_ = popup_highlight_;
        if (popup_highlight_ >= popup_first_ + kPopupRows) popup_first_ = popup_highlight_ - kPopupRows + 1;
    }
    [[nodiscard]] int popupHighlight() const { return popup_highlight_; }

    // The link at a point: what's on top there is in it, or it in that. (Not one cut off
    // there, or under something else.)
    [[nodiscard]] const std::string* linkAt(float page_x, float page_y) const {
        const std::string* href = linkAreaAt(page_x, page_y);
        if (!href) return nullptr;
        const web::Node* hit = boxAt(page_x, page_y);
        if (!hit) return href;
        for (const web::Node* n = hit; n; n = n->parent ? n->parent : n->shadow_host)
            if (const std::string* h = n->isElement() && n->name == "a" ? n->attr("href") : nullptr) return h;
        return linkIn(hit, href) ? href : nullptr;
    }
    // The <a> to there inside `hit`: an inline one has no box of its own.
    [[nodiscard]] static const web::Node* linkIn(const web::Node* hit, const std::string* href) {
        if (!href) return nullptr;
        std::vector<const web::Node*> todo{hit};
        while (!todo.empty()) {
            const web::Node* n = todo.back();
            todo.pop_back();
            if (n->isElement() && n->name == "a")
                if (const std::string* h = n->attr("href"); h && *h == *href) return n;
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
        return nullptr;
    }
    [[nodiscard]] const std::string* linkAreaAt(float page_x, float page_y) const {
        // Later areas are on top.
        for (auto it = layout_.links.rbegin(); it != layout_.links.rend(); ++it)
            if (const web::Shift by = pinShift(it->pin); page_x >= it->x + by.x && page_x < it->x + by.x + it->w && page_y >= it->y + by.y && page_y < it->y + by.y + it->h)
                return &it->href;
        return nullptr;
    }

    // Where an element with this id or name is on the page.
    [[nodiscard]] std::optional<float> anchorTop(const std::string& name) const {
        for (const web::ElementBox& b : layout_.boxes) {
            const std::string* id = b.node->attr("id");
            const std::string* anchor = b.node->isHtml("a") ? b.node->attr("name") : nullptr;
            if ((id && *id == name) || (anchor && *anchor == name)) return b.y;
        }
        return std::nullopt;
    }

    // (In the page's pixels; the scroll view's are the window's.)
    void scrollTo(float y) {
        if (auto* scroll = dynamic_cast<RenderScrollView*>(parentNode())) scroll->setScrollY(y * g_zoom);
        seen_scroll_ = scrollY();
    }
    void scrollBy(float dy) {
        if (auto* scroll = dynamic_cast<RenderScrollView*>(parentNode())) scroll->setScrollY(scroll->getScrollY() + dy * g_zoom);
    }
    [[nodiscard]] float scrollY() const {
        const auto* scroll = dynamic_cast<const RenderScrollView*>(parentNode());
        return scroll ? scroll->getScrollY() / g_zoom : 0;
    }
    // Across: how wide what's on the page is (worked out when it's asked for, once for a layout),
    // whether the user may go there (not where the page hides it), and where it is.
    [[nodiscard]] float reach() const {
        if (reach_ < 0) reach_ = page_ && page_->doc && styles_ && laid_out_width_ > 0 ? web::reachAcross(layout_, *page_->doc, *styles_) : 0;
        return reach_;
    }
    [[nodiscard]] bool goesAcross() const {
        if (!page_ || !page_->doc || !styles_ || laid_out_width_ <= 0 || reach() <= laid_out_width_ + 1) return false;
        for (const web::Node* n : {static_cast<const web::Node*>(page_->doc->documentElement()), static_cast<const web::Node*>(page_->doc->body())})
            if (const web::ComputedStyle* s = n ? styles_->styleOf(n) : nullptr; s && s->hides_x) return false;
        return true;
    }
    [[nodiscard]] float scrollX() const {
        const auto* scroll = dynamic_cast<const RenderScrollView*>(parentNode());
        return scroll ? scroll->getScrollX() / g_zoom : 0;
    }
    void scrollAcross(float x) {
        if (auto* scroll = dynamic_cast<RenderScrollView*>(parentNode())) scroll->setScrollX(std::clamp(x, 0.0f, std::max(0.0f, reach() - laid_out_width_)) * g_zoom), scroll->applyScroll();
        seen_across_ = scrollX();
    }
    // (Before it's laid out: as far as it then goes.)
    void putAcross(float x) {
        if (auto* scroll = dynamic_cast<RenderScrollView*>(parentNode())) scroll->setScrollX(x * g_zoom);
        seen_across_ = x;
    }
    // As little as shows what's from `x` on (its start, if it's wider than the window).
    void showAcross(float x, float w) {
        const float left = scrollX();
        if (x < left) scrollAcross(x);
        else if (x + w > left + laid_out_width_) scrollAcross(std::min(x, x + w - laid_out_width_));
    }
    mutable float reach_ = -1;   // (-1: laid out or drawn anew since)

    // ── Find on the page (Ctrl+F) ──
    // `query` looked for in the text as drawn, case and runs of spaces aside; every match
    // lit, the current one brighter. Found again whenever the page is laid out anew.
    void find(const std::string& query) {
        std::string q;
        foldInto(q, query);
        while (!q.empty() && q.back() == ' ') q.pop_back();
        if (!q.empty() && q.front() == ' ') q.erase(0, 1);
        if (q == find_query_) return;
        find_query_ = std::move(q);
        find_current_ = 0;
        findAgain();
        find_scroll_ = true;
        repaint();
    }
    // To the next match (or the one before), round the end.
    void findStep(int step) {
        ensureFound();
        if (find_count_ == 0) return;
        find_current_ = (find_current_ + find_count_ + static_cast<size_t>(step < 0 ? find_count_ - 1 : 1)) % find_count_;
        find_scroll_ = true;
        repaint();
    }
    void endFind() {
        find_query_.clear();
        findAgain();
        repaint();
    }
    // Which match is the current one (from 1; 0 for none) and how many there are.
    [[nodiscard]] std::pair<size_t, size_t> findCount() {
        ensureFound();
        return {find_count_ ? find_current_ + 1 : 0, find_count_};
    }

    // ── Printing, as Edge prints a page ──────────────────────────────────────────────
    // The page laid out again for paper: its @media print rules, as wide as the paper
    // (less its margins) is at 96 to the inch, cut into pages where no line of text is
    // cut in two. Its text stays text; its pictures are pictures; backgrounds aren't
    // printed (Edge's "Background graphics", off at first). At the top of each page the
    // date and the page's title, at the bottom its address and "2 / 5".
    static constexpr float kPrintMargin = 36;      // points, each side (half an inch)
    static constexpr float kPointsPerPx = 0.75f;   // 72 points, 96 CSS pixels to the inch

    // Print-only style sheets of the page not here yet, asked for now: how many.
    size_t printSheetsComing() {
        if (!page_ || !page_->doc) return 0;
        std::vector<std::string> missing;
        (void)printStyles(800, 1000, missing);
        if (!missing.empty() && on_sheets_) {
            for (const std::string& url : missing) page_->sheets_requested.insert(url);
            on_sheets_(page_, missing);
        }
        size_t coming = 0;
        for (const std::string& url : page_->sheets_requested)
            if (!page_->sheets.count(url)) ++coming;
        return coming;
    }

    std::string printPdf(fbx::xkit::Paper paper, fbx::xkit::PrintRange range, const std::string& title, const std::string& url, std::string& error) {
        if (!page_ || !page_->doc) {
            error = "There's no page to print.";
            return {};
        }
        const fbx::xkit::PaperSize size = fbx::xkit::paperSize(paper);
        const float content_w = size.width - 2 * kPrintMargin, content_h = size.height - 2 * kPrintMargin;
        const float width = std::floor(content_w / kPointsPerPx);
        std::vector<std::string> missing;
        const std::unique_ptr<web::StyledDocument> styles = printStyles(width, content_h / kPointsPerPx, missing);
        const web::PageLayout laid = web::layoutPage(*page_->doc, *styles, measurer_, &images_, width, content_h / kPointsPerPx, &page_->forms);
        // Wider than the paper (a page with a fixed width): made smaller to fit, as Edge does
        // (to half its size at most).
        float extent = width, bottom = laid.height;
        for (const web::PaintOp& op : laid.ops)
            if (op.kind == web::PaintKind::Text || op.kind == web::PaintKind::Image || op.kind == web::PaintKind::Svg) {
                extent = std::max(extent, op.x + op.w);
                bottom = std::max(bottom, op.y + op.h);
            }
        const float scale = content_w / std::min(extent, 2 * width);   // points a pixel
        const float page_px = content_h / scale;
        const std::vector<float> breaks = printBreaks(laid, page_px, bottom);
        const int pages = static_cast<int>(breaks.size()) - 1;
        const int from = range.from > 0 ? range.from : 1, to = range.to > 0 ? std::min(range.to, pages) : pages;
        if (from > pages || from > to) {
            error = fbx::xkit::trf(pages == 1 ? "The page has {0} page to print." : "The page has {0} pages to print.", {std::to_string(pages)});
            return {};
        }
        fbx::xkit::PdfWriter pdf;
        auto* plain = fbx::xrender::FontManager::getFace("", fbx::xrender::FontWeight::Regular, fbx::xrender::FontStyle::Normal);
        char date[64] = "";
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        if (localtime_r(&now, &local)) std::strftime(date, sizeof date, "%Y-%m-%d %H:%M", &local);
        web::FontSpec small;
        small.size = 9 / kPointsPerPx;   // (measured as pixels: 9 points)
        const auto measure = [&](const std::string& t) { return measurer_.width(t, small) * kPointsPerPx; };
        const auto fit = [](std::string t, size_t most) {
            if (t.size() <= most) return t;
            size_t keep = most;
            while (keep > 0 && (static_cast<unsigned char>(t[keep]) & 0xC0) == 0x80) --keep;
            return t.substr(0, keep) + "…";
        };
        const std::string head = fit(title, 90), foot = fit(url, 110);
        constexpr fbx::xkit::PdfColor kGrey{0.35f, 0.35f, 0.35f};
        for (int p = from; p <= to; ++p) {
            pdf.newPage(size.width, size.height);
            if (plain) {
                pdf.text(kPrintMargin, 22, 9, date, plain, kGrey);
                if (!head.empty()) pdf.text(std::max(kPrintMargin + measure(date) + 18, (size.width - measure(head)) / 2), 22, 9, head, plain, kGrey);
                pdf.text(kPrintMargin, size.height - 16, 9, foot, plain, kGrey);
                const std::string count = std::to_string(p) + " / " + std::to_string(pages);
                pdf.text(size.width - kPrintMargin - measure(count), size.height - 16, 9, count, plain, kGrey);
            }
            printPage(pdf, laid, styles.get(), breaks[static_cast<size_t>(p - 1)], breaks[static_cast<size_t>(p)], scale);
        }
        return pdf.finish(title);
    }

    // ── Text selected with the mouse, as in Edge ─────────────────────────────────────
    // A place in the page's text: a text run (an op) and a byte in it, at a character's
    // start. The page's text is its runs in the order they're drawn, as find has it.
    struct TextSpot {
        size_t op = 0, byte = 0;
        bool operator<(const TextSpot& o) const { return op != o.op ? op < o.op : byte < o.byte; }
        bool operator==(const TextSpot& o) const { return op == o.op && byte == o.byte; }
    };
    // The innermost frame an op is of (its <iframe>), or null: the page's own.
    [[nodiscard]] const web::Node* frameOfOp(size_t i) const {
        if (op_frames_gen_ != layout_gen_ || op_frames_.size() != layout_.ops.size()) {
            op_frames_gen_ = layout_gen_;
            op_frames_.assign(layout_.ops.size(), nullptr);
            std::vector<const web::Node*> in{nullptr};
            for (size_t k = 0; k < layout_.ops.size() && !frames_.empty(); ++k) {
                const web::PaintOp& op = layout_.ops[k];
                const bool frames = op.node && op.node->isHtml("iframe");
                if (op.kind == web::PaintKind::ClipBegin && frames) in.push_back(op.node);
                op_frames_[k] = in.back();
                if (op.kind == web::PaintKind::ClipEnd && frames && in.size() > 1) in.pop_back();
            }
        }
        return op_frames_[i];
    }
    // Text that a selection begun in sel_frame_ can have in it: that frame's (or the page's).
    [[nodiscard]] bool inReach(size_t i) const {
        return selectable(layout_.ops[i]) && frameOfOp(i) == sel_frame_ && (!sel_host_ || web::isOrHolds(sel_host_, layout_.ops[i].node));
    }
    // Whether what's selected is for a page's scripts to see: it's in it, or in a blank frame
    // they filled.
    [[nodiscard]] bool selectionIsFor(const Page* p) const {
        const auto f = frames_.find(sel_frame_);
        return f == frames_.end() ? !sel_frame_ && p == page_.get() : f->second.page && (f->second.page.get() == p || f->second.page->live_in.get() == p);
    }
    // The frame that has the keys (null: the page), for what's of all of it (Ctrl+A).
    void keysIn(const std::shared_ptr<Page>& frame) { keys_in_ = frame; }
    [[nodiscard]] Page* keysPage() const {
        const std::shared_ptr<Page> f = keys_in_.lock();
        return f && frameOf(f.get()) ? f.get() : page_.get();
    }
    // A press: `clicks` 1 begins a selection there, 2 a word, 3 its paragraph; 0 none (a link's).
    // In `frame`, only its own text; else only the page's.
    // In an editable box (`host`), only what's in that; and a press beside its text is by the nearest.
    void beginSelection(float page_x, float page_y, int clicks, const web::Node* frame = nullptr, const web::Node* host = nullptr) {
        clearSelection();
        if (clicks <= 0) return;
        sel_frame_ = frame;
        sel_host_ = host;
        caret_x_ = -1;
        const auto spot = textSpotAt(page_x, page_y, clicks == 1 && !host);
        if (!spot) return caretInEmpty();
        sel_anchor_ = sel_focus_ = *spot;
        if (clicks == 2) wordAround(*spot);
        else if (clicks >= 3) paragraphAround(*spot);
        selectionChanged();
        tellSelection();
    }
    // The pointer, dragged: the selection reaches it.
    void extendSelection(float page_x, float page_y) {
        checkSelection();   // (laid out again since: its runs found again first)
        if (!sel_anchor_) return;
        const auto spot = textSpotAt(page_x, page_y, false);
        if (!spot || (sel_focus_ && *spot == *sel_focus_)) return;
        sel_focus_ = *spot;
        selectionChanged();
        tellSelection();
    }
    void selectAllText() {
        clearSelection();
        const Page* in = keysPage();
        sel_frame_ = frameOf(in);
        // (In an editable box: all of it, and no more.)
        if (in && in->forms.focused && web::editingHost(in->forms.focused) == in->forms.focused) sel_host_ = in->forms.focused;
        const auto [first, last] = reachEnds();
        if (!first) return caretInEmpty();
        sel_anchor_ = first;
        sel_focus_ = last;
        selectionChanged();
        tellSelection();
    }
    void clearSelection() {
        const bool any = sel_anchor_ || !sel_pieces_.empty() || sel_empty_ || sel_away_;
        sel_away_ = false;
        composing_.clear();
        sel_anchor_.reset();
        sel_focus_.reset();
        sel_pieces_.clear();
        sel_empty_ = false;
        sel_host_ = nullptr;
        if (!any) return;
        repaint();
        tellSelection();
        sel_frame_ = nullptr;
    }

    // What an input method is putting together in an editable box: drawn at the caret, and the
    // page's only once it's finished (an editor with a text of its own makes nothing of half a syllable).
    void setComposing(const std::string& text) {
        if (text == composing_) return;
        composing_ = text;
        repaint();
    }
    // The caret in an editable box, which is its selection's moving end: with nothing selected,
    // drawn while the box has the keyboard.
    [[nodiscard]] const web::Node* selectionHost() {
        checkSelection();
        return sel_anchor_ || sel_empty_ ? sel_host_ : nullptr;
    }
    [[nodiscard]] bool selectionAway() {
        checkSelection();
        return sel_away_;
    }
    // At the start of `host` (in a frame, that's its <iframe>).
    void caretAtStart(const web::Node* host, const web::Node* frame) {
        clearSelection();
        sel_frame_ = frame;
        sel_host_ = host;
        caret_x_ = -1;
        const auto [first, last] = reachEnds();
        if (!first) return caretInEmpty();
        sel_anchor_ = sel_focus_ = first;
        selectionChanged();
        tellSelection();
    }
    // A key that moves it, in the box that has the keyboard; `extend` (Shift): selecting; `all`
    // (Ctrl): by words, or to the start or end of it all.
    void moveCaret(const Page* p, const web::Node* host, int key, bool extend, bool all) {
        constexpr int kHome = 102, kUp = 103, kLeft = 105, kRight = 106, kEnd = 107, kDown = 108;
        if (selectionAway()) freshFrames();
        if (selectionHost() != host) caretAtStart(host, frameOf(p));
        if (!sel_anchor_ || !sel_focus_) return;
        const auto [first, last] = reachEnds();
        if (!first) return;
        const TextSpot from = std::min(*sel_anchor_, *sel_focus_), upto = std::max(*sel_anchor_, *sel_focus_);
        const bool some = !(from == upto) && !extend;
        TextSpot to = *sel_focus_;
        if (key == kLeft) to = some && !all ? from : all ? spotByWord(to, false) : spotBefore(to);
        else if (key == kRight) to = some && !all ? upto : all ? spotByWord(to, true) : spotAfter(to);
        else if (key == kHome) to = all ? *first : lineEnd(to, false);
        else if (key == kEnd) to = all ? *last : lineEnd(to, true);
        else if (key == kUp || key == kDown) {
            if (caret_x_ < 0) caret_x_ = spotX(to);
            to = spotByLine(to, key == kDown, caret_x_).value_or(key == kDown ? *last : *first);
        }
        if (key != kUp && key != kDown) caret_x_ = -1;
        sel_focus_ = to;
        if (!extend) sel_anchor_ = to;
        selectionChanged();
        tellSelection();
        revealCaret();
    }
    // Where the caret is now, and the pin it moves with.
    [[nodiscard]] std::optional<std::pair<web::ElementRect, int>> caretRect() {
        checkSelection();
        if (!sel_host_) return std::nullopt;
        if (sel_empty_) {
            auto at = placeOf(selectionPage(), sel_host_);
            if (at) at->first.w = 1, at->first.h = std::min(at->first.h, 24.0f);
            return at;
        }
        if (!sel_focus_ || sel_focus_->op >= layout_.ops.size()) return std::nullopt;
        const web::PaintOp& op = layout_.ops[sel_focus_->op];
        std::vector<int> pins;
        for (size_t i = 0; i < sel_focus_->op; ++i) {
            if (layout_.ops[i].kind == web::PaintKind::PinBegin) pins.push_back(layout_.ops[i].pin);
            else if (layout_.ops[i].kind == web::PaintKind::PinEnd && !pins.empty()) pins.pop_back();
        }
        const int pin = pins.empty() ? -1 : pins.back();
        const web::Shift by = pinShift(pin);
        return std::pair{web::ElementRect{spotX(*sel_focus_) + by.x, op.y + by.y, 1, op.h}, pin};
    }
    void revealCaret() {
        checkSelection();
        if (!sel_host_ || !sel_focus_ || sel_focus_->op >= layout_.ops.size()) return;
        revealAt(layout_.ops[sel_focus_->op].node, [&] { return caretRect(); }, true);
    }
    // In the window: for an input method's list.
    [[nodiscard]] std::array<float, 3> caretInWindow() {
        const Offset at = getAbsoluteOffset();
        const auto r = caretRect();
        if (!r) return {at.x_, g_bars, 16.0f};
        return {at.x_ + r->first.x * g_zoom, at.y_ + r->first.y * g_zoom, r->first.h * g_zoom};
    }
    [[nodiscard]] bool hasSelection() {
        checkSelection();
        return sel_anchor_ && sel_focus_ && !(*sel_anchor_ == *sel_focus_);
    }
    // What's selected, as text: a run that goes on where the last one stopped joined to
    // it, one further along its line after a space, one on another line after a line end,
    // unless that line only goes on from the one before.
    [[nodiscard]] std::string selectedText() {
        if (!hasSelection()) return {};
        const TextSpot from = std::min(*sel_anchor_, *sel_focus_), to = std::max(*sel_anchor_, *sel_focus_);
        std::string out;
        float last_right = 0, last_y = 0, last_h = 0;
        bool any = false;
        const web::Node* last_block = nullptr;   // what the run before is a paragraph of
        // (A paragraph or a heading has a blank line around it, as it does to look at.)
        const auto apart = [](const web::Node* block) {
            return block && std::ranges::any_of(std::initializer_list<const char*>{"p", "h1", "h2", "h3", "h4", "h5", "h6"}, [&](const char* t) { return block->isHtml(t); });
        };
        for (size_t i = from.op; i <= to.op && i < layout_.ops.size(); ++i) {
            const web::PaintOp& op = layout_.ops[i];
            if (!inReach(i)) continue;
            const size_t b0 = i == from.op ? std::min(from.byte, op.text.size()) : 0;
            const size_t b1 = i == to.op ? std::min(to.byte, op.text.size()) : op.text.size();
            if (b1 <= b0 && !blankLine(op)) continue;
            const web::Node* block = blockOf(op.node);
            if (any) {
                const bool same_line = std::abs(op.y - last_y) < std::max(2.0f, std::min(op.h, last_h) / 2);
                if (!same_line) {
                    // (One that only ran out of room goes on: in a paragraph.)
                    if (op.join == web::LineJoin::Hyphen && !out.empty() && out.back() == '-') out.pop_back();
                    if (op.join == web::LineJoin::None || op.join == web::LineJoin::Space) {
                        while (!out.empty() && out.back() == ' ') out.pop_back();
                        out += op.join == web::LineJoin::Space ? " " : block != last_block && (apart(block) || apart(last_block)) ? "\n\n" : "\n";
                    }
                } else if (op.x - last_right > 2 && !out.empty() && out.back() != ' ' && op.text[b0] != ' ') {
                    out += ' ';
                }
            }
            out.append(op.text, b0, b1 - b0);
            any = true;
            last_block = block;
            last_right = op.x + op.w;
            last_y = op.y;
            last_h = op.h;
            if (out.size() > (16u << 20)) break;   // (16 MB of text is plenty)
        }
        for (char& c : out)
            if (c == '\t') c = ' ';
        return out;
    }
    // What's selected begins in this (an element); none: the page.
    [[nodiscard]] const web::Node* selectedIn() {
        const auto s = pageSelection();
        const web::Node* n = s ? s->anchor : nullptr;
        const Page* p = keysPage();
        if (n && n->type == web::NodeType::Text) n = n->parent;
        const web::Node* top = n;
        while (top && top->parent) top = top->parent;
        return p && p->doc && top == p->doc->root() ? n : nullptr;
    }
    // The same as HTML, with how it's marked: only where the page has scripts.
    [[nodiscard]] std::string selectedHtml() {
        const Page* p = hasSelection() ? selectionPage() : nullptr;
        return p && p->script && p->doc ? p->script->copied(p->doc->root()) : std::string{};
    }
    // What's selected, as the page's scripts have it: from which place in which text node to
    // which (a list's marker or a ::before is nobody's text: from the next, or to the last).
    using PageSelection = web::PageScript::Host::PageSelection;
    [[nodiscard]] std::optional<PageSelection> pageSelection() {
        if (!hasSelection()) {
            // (A caret, in an editable box; in an empty one, the box's start.)
            if (!selectionHost()) return std::nullopt;
            if (sel_empty_) return boxShown(sel_host_) ? std::optional(PageSelection{sel_host_, 0, sel_host_, 0, {}}) : std::nullopt;
            const size_t at = placeOfSpot(*sel_focus_);
            const web::Node* n = layout_.ops[sel_focus_->op].node;
            return PageSelection{n, at, n, at, {}};
        }
        TextSpot from = std::min(*sel_anchor_, *sel_focus_), to = std::max(*sel_anchor_, *sel_focus_);
        const auto has = [&](size_t i) { return inReach(i) && layout_.ops[i].node; };
        // (In an editable box each place is one: a line's end taken along joins two when it's deleted.)
        while (!sel_host_ && from.op < to.op && (!has(from.op) || from.byte >= layout_.ops[from.op].text.size())) from = {from.op + 1, 0};
        while (!sel_host_ && to.op > from.op && (!has(to.op) || to.byte == 0)) to = {to.op - 1, layout_.ops[to.op - 1].text.size()};
        if (!has(from.op) || !has(to.op)) return std::nullopt;
        const auto place = [&](const TextSpot& s) { return placeOfSpot(s); };
        PageSelection out{layout_.ops[from.op].node, place(from), layout_.ops[to.op].node, place(to), selectedText()};
        if (*sel_focus_ < *sel_anchor_) {
            std::swap(out.anchor, out.focus);
            std::swap(out.anchor_at, out.focus_at);
        }
        return out;
    }
    // A script selects (null: nothing).
    void selectPage(const web::Node* root, const PageSelection* s) {
        const web::Node* frame = nullptr;
        if (!page_ || !page_->doc || root != page_->doc->root()) {
            const std::shared_ptr<Page> in = frameOwning(root);
            if (!in) return;   // (not shown)
            frame = frameOf(in.get());
        }
        if (s || sel_frame_ == frame) clearSelection();   // (none: what's selected elsewhere stays)
        if (!s) return;
        sel_frame_ = frame;
        const web::Node* host = web::editingHost(s->anchor);
        sel_host_ = host == web::editingHost(s->focus) ? host : nullptr;
        caret_x_ = -1;
        const auto spot = [&](const web::Node* n, size_t at, bool ends) { return spotOfPlace(n, at, ends); };
        // (Which is the end isn't known till both are found: as if forwards, then the other way.)
        auto a = spot(s->anchor, s->anchor_at, false), f = spot(s->focus, s->focus_at, true);
        if (a && f && *f < *a) {
            a = spot(s->anchor, s->anchor_at, true);
            f = spot(s->focus, s->focus_at, false);
        }
        if (s->anchor == s->focus && s->anchor_at == s->focus_at) f = a;
        if (!a || !f || (*a == *f && !sel_host_)) {
            sel_host_ = nullptr;
            return;
        }
        sel_anchor_ = a;
        sel_focus_ = f;
        selectionChanged();
        tellSelection();
    }
    // The runs a text node's drawn in, and which of them `op` is.
    [[nodiscard]] std::pair<std::vector<std::string_view>, size_t> runsOf(const web::Node* n, size_t op) const {
        std::pair<std::vector<std::string_view>, size_t> out;
        for (size_t i = 0; i < layout_.ops.size(); ++i) {
            if (!inReach(i) || layout_.ops[i].node != n) continue;
            if (i == op) out.second = out.first.size();
            out.first.push_back(layout_.ops[i].text);
        }
        return out;
    }
    // Whoever's text it's of is told.
    void tellSelection() {
        const auto f = frames_.find(sel_frame_);
        const std::shared_ptr<Page> whose = f != frames_.end() ? f->second.page : page_;
        if (whose && whose->script) whose->script->pageSelectionMoved();
    }
    // Whether the point is on text (the pointer's an I-beam there, as in browsers).
    [[nodiscard]] bool onText(float page_x, float page_y) const {
        std::vector<int> pins;
        for (const web::PaintOp& op : layout_.ops) {
            if (op.kind == web::PaintKind::PinBegin) pins.push_back(op.pin);
            else if (op.kind == web::PaintKind::PinEnd) { if (!pins.empty()) pins.pop_back(); }
            if (!selectable(op)) continue;
            const web::Shift by = pinShift(pins.empty() ? -1 : pins.back());
            const float left = op.x + by.x, top = op.y + by.y;
            if (page_x >= left && page_x < left + op.w && page_y >= top && page_y < top + op.h) return true;
        }
        return false;
    }

private:
    static constexpr int kPopupRows = 12;

    std::unique_ptr<web::StyledDocument> printStyles(float width, float height, std::vector<std::string>& missing) {
        web::css::MediaContext media{width, height, nullptr, fonts_epoch_};
        media.print = true;
        const auto ch = [this](const web::ComputedStyle& s) { return web::chWidth(measurer_, s); };
        return std::make_unique<web::StyledDocument>(*page_->doc, media, sheetLoader(missing), ch, &page_->forms);
    }
    // Where each page starts, and where the last ends: a page's length on, or earlier
    // where a line of text (or a picture shorter than a page) would be cut by it.
    static std::vector<float> printBreaks(const web::PageLayout& laid, float page_px, float bottom) {
        std::vector<float> at{0};
        while (at.back() + page_px < bottom - 1 && at.size() < 2000) {
            const float top = at.back();
            float cut = top + page_px;
            for (const web::PaintOp& op : laid.ops) {
                const bool text = op.kind == web::PaintKind::Text;
                const bool picture = op.kind == web::PaintKind::Image || op.kind == web::PaintKind::Svg;
                if (!text && !picture) continue;
                if (op.y < cut && op.y + op.h > cut && op.y > top + page_px * 0.25f && op.h < page_px * (text ? 0.5f : 1.0f))
                    cut = op.y;
            }
            at.push_back(cut);
        }
        at.push_back(std::max(bottom, at.back() + 1));
        if (at.size() > 2 && at[at.size() - 1] - at[at.size() - 2] < 1) at.erase(at.end() - 2);
        return at;
    }
    // A page's part of the laid-out page: what starts in [top, end), inside what clips it.
    void printPage(fbx::xkit::PdfWriter& pdf, const web::PageLayout& laid, const web::StyledDocument* styles, float top, float end, float scale) {
        const auto X = [&](float x) { return kPrintMargin + x * scale; };
        const auto Y = [&](float y) { return kPrintMargin + (y - top) * scale; };
        struct Box { float x0, y0, x1, y1; };
        std::vector<Box> clips;
        // Mostly inside what clips it (text hidden for screen readers, in a 1-pixel box, isn't).
        const auto shown = [&](const web::PaintOp& op) {
            if (clips.empty()) return true;
            const Box& c = clips.back();
            const float w = std::max(0.0f, std::min(c.x1, op.x + op.w) - std::max(c.x0, op.x));
            const float h = std::max(0.0f, std::min(c.y1, op.y + op.h) - std::max(c.y0, op.y));
            return w * h >= 0.5f * std::max(0.01f, op.w * op.h);
        };
        const auto colour = [](web::Color c) {
            fbx::xkit::PdfColor out{c.r / 255.0f, c.g / 255.0f, c.b / 255.0f};
            return out;
        };
        for (const web::PaintOp& op : laid.ops) {
            if (op.kind == web::PaintKind::ClipBegin) {
                Box b{op.x, op.y, op.x + op.w, op.y + op.h};
                if (!clips.empty()) {
                    const Box& c = clips.back();
                    b = {std::max(b.x0, c.x0), std::max(b.y0, c.y0), std::min(b.x1, c.x1), std::min(b.y1, c.y1)};
                }
                clips.push_back(b);
                continue;
            }
            if (op.kind == web::PaintKind::ClipEnd) {
                if (!clips.empty()) clips.pop_back();
                continue;
            }
            if (op.y < top || op.y >= end || !shown(op)) continue;
            switch (op.kind) {
                case web::PaintKind::Text: {
                    if (op.text.empty()) break;
                    web::Color c = op.gradient && !op.gradient->stops.empty() ? op.gradient->stops.front().color : op.color;
                    if (c.a < 40 && !op.gradient) break;
                    // Light text, its background not printed: dark, to be read on paper.
                    if (0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b > 200) c = web::Color{0, 0, 0, 255};
                    const float baseline = op.y + measurer_.ascent(op.font);
                    std::vector<std::pair<web::PaintOp, float>> pieces;
                    if (op.font.letter_spacing == 0) pieces.emplace_back(op, 0.0f);
                    else pieces = spacedPieces(op);
                    for (const auto& [piece, at] : pieces) {
                        float x = op.x + at;
                        for (const web::FontRun& run : web::fontRuns(piece.text, piece.font)) {
                            const std::string part = piece.text.substr(run.begin, run.end - run.begin);
                            const auto weight = static_cast<fbx::xrender::FontWeight>(std::clamp((piece.font.weight + 50) / 100 * 100, 100, 900));
                            auto* face = fbx::xrender::FontManager::getFace(run.family, weight,
                                                                           piece.font.italic ? fbx::xrender::FontStyle::Italic : fbx::xrender::FontStyle::Normal);
                            if (!face) face = fbx::xrender::FontManager::getFace("", weight, fbx::xrender::FontStyle::Normal);
                            if (face) pdf.text(X(x), Y(baseline), piece.font.size * scale, part, face, colour(c));
                            x += measurer_.width(part, piece.font);
                        }
                    }
                    break;
                }
                case web::PaintKind::Image: {
                    // A picture of the page's own (<img>, <canvas>, <video>'s); not a background.
                    if (!op.node || op.text == web::kFrameSource || op.w <= 0 || op.h <= 0) break;
                    const LoadedImage* loaded = op.text == web::kCanvasSource ? canvasImage(op.node) : images_.find(op.text);
                    if (!loaded) break;
                    web::Raster r;
                    if (loaded->svg) {
                        const auto [pw, ph] = rasterSize(op.w * 2, op.h * 2);
                        r = loaded->svg->render(pw, ph, &svgTexts());
                    } else {
                        r = web::Raster{loaded->width, loaded->height, loaded->shownPixels()};
                        if (op.u0 > 0 || op.v0 > 0 || op.u1 < 1 || op.v1 < 1) r = croppedTo(std::move(r), op);
                    }
                    if (!r.empty() && r.rgba.size() >= static_cast<size_t>(r.width) * r.height * 4)
                        pdf.picture(X(op.x), Y(op.y), op.w * scale, op.h * scale, r.rgba.data(), r.width, r.height);
                    break;
                }
                case web::PaintKind::Svg: {
                    if (!op.node || op.w <= 0 || op.h <= 0) break;
                    const auto [pw, ph] = rasterSize(op.w * 2, op.h * 2);
                    const web::Raster r = svgRaster(op, pw, ph, styles);
                    if (!r.empty() && r.rgba.size() >= static_cast<size_t>(r.width) * r.height * 4)
                        pdf.picture(X(op.x), Y(op.y), op.w * scale, op.h * scale, r.rgba.data(), r.width, r.height);
                    break;
                }
                case web::PaintKind::Rect: {
                    // Lines (rules, borders, underlines) are printed; backgrounds aren't.
                    const web::Color c = op.color;
                    const bool line = std::min(op.w, op.h) <= 3 && std::max(op.w, op.h) >= 6;
                    if (line && c.a > 100 && 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b < 235)
                        pdf.rect(X(op.x), Y(op.y), op.w * scale, std::max(op.h * scale, 0.5f), colour(c));
                    break;
                }
                default: break;
            }
        }
    }

    // The first and last places there are for a selection in reach.
    [[nodiscard]] std::pair<std::optional<TextSpot>, std::optional<TextSpot>> reachEnds() const {
        std::pair<std::optional<TextSpot>, std::optional<TextSpot>> out;
        for (size_t i = 0; i < layout_.ops.size(); ++i) {
            if (!inReach(i)) continue;
            if (!out.first) out.first = TextSpot{i, 0};
            out.second = TextSpot{i, layout_.ops[i].text.size()};
        }
        return out;
    }
    // An editable box without text: the caret's at its start.
    void caretInEmpty() {
        if (!sel_host_) return;
        sel_empty_ = true;
        sel_gen_ = layout_gen_;
        repaint();
        tellSelection();
    }
    [[nodiscard]] bool boxShown(const web::Node* n) const {
        const auto f = frames_.find(sel_frame_);
        return placeOf(f != frames_.end() ? f->second.page.get() : page_.get(), n).has_value();
    }
    [[nodiscard]] size_t placeOfSpot(const TextSpot& s) const {
        const auto [runs, which] = runsOf(layout_.ops[s.op].node, s.op);
        return web::placeInData(layout_.ops[s.op].node->data, runs, which, s.byte);
    }
    [[nodiscard]] std::optional<TextSpot> spotOfPlace(const web::Node* n, size_t at, bool ends) const {
        const auto [runs, which] = runsOf(n, 0);
        if (runs.empty()) return std::nullopt;
        const auto [run, byte] = web::placeInRuns(n->data, runs, at, ends);
        for (size_t i = 0, r = 0; i < layout_.ops.size(); ++i)
            if (inReach(i) && layout_.ops[i].node == n && r++ == run) return TextSpot{i, byte};
        return std::nullopt;
    }
    [[nodiscard]] float spotX(const TextSpot& s) {
        const web::PaintOp& op = layout_.ops[s.op];
        return op.x + (s.byte ? measurer_.width(std::string_view(op.text).substr(0, s.byte), op.font) : 0);
    }
    // Runs beside each other on a line (their middles near the same height).
    [[nodiscard]] static bool sameLine(const web::PaintOp& a, const web::PaintOp& b) {
        return std::abs(a.y + a.h / 2 - b.y - b.h / 2) < std::max(2.0f, std::min(a.h, b.h) / 2);
    }
    // Whether the end of run `i` and the start of `j`, the next, are one place in the text: they
    // touch, or a word's broken there without a space.
    [[nodiscard]] bool joined(size_t i, size_t j) const {
        const web::PaintOp &a = layout_.ops[i], &b = layout_.ops[j];
        if (sameLine(a, b) && std::abs(b.x - a.x - a.w) <= 1) return true;
        return a.node == b.node && placeOfSpot({i, a.text.size()}) == placeOfSpot({j, 0});
    }
    [[nodiscard]] TextSpot spotAfter(TextSpot s) const {
        TextEditState e;
        e.text = layout_.ops[s.op].text;
        if (s.byte < e.text.size()) return {s.op, e.nextIndex(s.byte)};
        for (size_t j = s.op + 1; j < layout_.ops.size(); ++j) {
            if (!inReach(j)) continue;
            if (!joined(s.op, j)) return {j, 0};
            e.text = layout_.ops[j].text;
            return {j, e.nextIndex(0)};
        }
        return s;
    }
    [[nodiscard]] TextSpot spotBefore(TextSpot s) const {
        TextEditState e;
        e.text = layout_.ops[s.op].text;
        if (s.byte > 0) return {s.op, e.prevIndex(s.byte)};
        for (size_t j = s.op; j-- > 0;) {
            if (!inReach(j)) continue;
            e.text = layout_.ops[j].text;
            return {j, joined(j, s.op) ? e.prevIndex(e.text.size()) : e.text.size()};
        }
        return s;
    }
    // Where the next word starts, or this one (the last, from its start). Another line is a space.
    [[nodiscard]] TextSpot spotByWord(TextSpot s, bool on) const {
        const auto step = [&](TextSpot& to) {                // what's passed: a kind of letter; 0: the end
            to = on ? spotAfter(s) : spotBefore(s);
            if (to == s) return 0;
            const size_t op = to.op, byte = !on ? to.byte : to.op == s.op ? s.byte : 0;
            TextEditState e;
            e.text = layout_.ops[op].text;
            if (byte >= e.text.size() || (on && to.op != s.op && to.byte == 0)) return 2;
            return e.classAt(byte);
        };
        TextSpot to{};
        int k = step(to);
        if (!on) while (k == 2) s = to, k = step(to);
        for (const int word = k; k != 0 && k != 2 && k == word;) s = to, k = step(to);
        if (on) while (k == 2) s = to, k = step(to);
        return s;
    }
    // The end of its line (or the start), in its own block: a table's next column isn't its line's.
    [[nodiscard]] TextSpot lineEnd(const TextSpot& s, bool end) const {
        const web::PaintOp& at = layout_.ops[s.op];
        const web::Node* block = blockOf(at.node);
        size_t best = s.op;
        for (size_t i = 0; i < layout_.ops.size(); ++i) {
            const web::PaintOp& op = layout_.ops[i];
            if (!inReach(i) || !sameLine(at, op) || blockOf(op.node) != block) continue;
            if (end ? op.x + op.w > layout_.ops[best].x + layout_.ops[best].w : op.x < layout_.ops[best].x) best = i;
        }
        return {best, end ? layout_.ops[best].text.size() : 0};
    }
    // A line down (or up), as near `x` along it as can be; none past the last.
    [[nodiscard]] std::optional<TextSpot> spotByLine(const TextSpot& s, bool down, float x) {
        const web::PaintOp& at = layout_.ops[s.op];
        const auto middle = [](const web::PaintOp& op) { return op.y + op.h / 2; };
        std::optional<size_t> line, best;
        for (size_t i = 0; i < layout_.ops.size(); ++i) {
            const web::PaintOp& op = layout_.ops[i];
            if (!inReach(i) || sameLine(at, op) || (middle(op) > middle(at)) != down) continue;
            if (!line || std::abs(middle(op) - middle(at)) < std::abs(middle(layout_.ops[*line]) - middle(at))) line = i;
        }
        if (!line) return std::nullopt;
        const auto away = [&](const web::PaintOp& op) { return x < op.x ? op.x - x : std::max(0.0f, x - op.x - op.w); };
        for (size_t i = 0; i < layout_.ops.size(); ++i)
            if (inReach(i) && sameLine(layout_.ops[*line], layout_.ops[i]) && (!best || away(layout_.ops[i]) < away(layout_.ops[*best]))) best = i;
        return TextSpot{*best, byteNear(layout_.ops[*best], x)};
    }
    // The character boundary of a run nearest `x`.
    [[nodiscard]] size_t byteNear(const web::PaintOp& op, float x) {
        const std::string_view text = op.text;
        size_t byte = 0;
        float nearest = std::abs(x - op.x);
        for (size_t j = 1; j <= text.size(); ++j) {
            if (j < text.size() && (static_cast<unsigned char>(text[j]) & 0xC0) == 0x80) continue;   // (inside a character)
            const float d = std::abs(x - op.x - measurer_.width(text.substr(0, j), op.font));
            if (d < nearest) {
                nearest = d;
                byte = j;
            }
        }
        return byte;
    }

    // The run nearest the point (its line first, then along it), and the character
    // boundary nearest it in that run. `within`: only a run the point is on.
    [[nodiscard]] std::optional<TextSpot> textSpotAt(float page_x, float page_y, bool within) {
        std::optional<size_t> best;
        float best_d = std::numeric_limits<float>::max(), best_x = 0;
        std::vector<int> pins;
        for (size_t i = 0; i < layout_.ops.size(); ++i) {
            const web::PaintOp& op = layout_.ops[i];
            if (op.kind == web::PaintKind::PinBegin) pins.push_back(op.pin);
            else if (op.kind == web::PaintKind::PinEnd) { if (!pins.empty()) pins.pop_back(); }
            if (!inReach(i)) continue;
            const web::Shift by = pinShift(pins.empty() ? -1 : pins.back());
            const float left = op.x + by.x, top = op.y + by.y;
            const float dy = page_y < top ? top - page_y : page_y > top + op.h ? page_y - (top + op.h) : 0;
            const float dx = page_x < left ? left - page_x : page_x > left + op.w ? page_x - (left + op.w) : 0;
            if (within && (dx > 0 || dy > 0)) continue;
            const float d = dy * 10000 + dx;
            if (d < best_d) {
                best_d = d;
                best = i;
                best_x = by.x;
            }
        }
        if (!best) return std::nullopt;
        const web::PaintOp& op = layout_.ops[*best];
        return TextSpot{*best, byteNear(op, page_x - best_x)};   // (as it's laid out)
    }
    // A run that's a field's own text (what's typed in it): not the page's, to select.
    static bool fieldText(const web::PaintOp& op) {
        for (const web::Node* n = op.node; n; n = n->parent ? n->parent : n->shadow_host)
            if (n->isHtml("input") || n->isHtml("textarea") || n->isHtml("select")) return true;
        return false;
    }
    // (A run without text is a blank line of an editable box.)
    [[nodiscard]] static bool blankLine(const web::PaintOp& op) { return op.text.empty() && op.node && op.node->isHtml("br"); }
    // (user-select: none: a code listing's line numbers aren't copied with it. What's edited always is.)
    [[nodiscard]] static bool selectable(const web::PaintOp& op) {
        return op.kind == web::PaintKind::Text && (!op.text.empty() || blankLine(op)) && !fieldText(op) && (!op.unselectable || web::editingHost(op.node));
    }
    static bool wordByte(unsigned char c) { return c >= 0x80 || std::isalnum(c) || c == '_' || c == '\''; }
    // A double-click: the word there (or the spaces, or the one mark).
    void wordAround(const TextSpot& at) {
        const std::string& text = layout_.ops[at.op].text;
        size_t b = std::min(at.byte, text.size()), e = b;
        if (e < text.size() && wordByte(static_cast<unsigned char>(text[e]))) {
            while (b > 0 && wordByte(static_cast<unsigned char>(text[b - 1]))) --b;
            while (e < text.size() && wordByte(static_cast<unsigned char>(text[e]))) ++e;
        } else if (e < text.size()) {
            ++e;
            while (e < text.size() && (static_cast<unsigned char>(text[e]) & 0xC0) == 0x80) ++e;
        } else if (b > 0) {   // (past the run's end: its last word)
            while (b > 0 && wordByte(static_cast<unsigned char>(text[b - 1]))) --b;
        }
        sel_anchor_ = TextSpot{at.op, b};
        sel_focus_ = TextSpot{at.op, e};
    }
    // The block a run is in: the nearest of its ancestors that's a paragraph's.
    static const web::Node* blockOf(const web::Node* n) {
        static constexpr const char* kBlocks[] = {"p", "div", "li", "td", "th", "h1", "h2", "h3", "h4", "h5", "h6", "pre", "blockquote",
                                                  "dd", "dt", "figcaption", "caption", "section", "article", "main", "header", "footer",
                                                  "nav", "aside", "summary", "body"};
        for (; n; n = n->parent)
            for (const char* b : kBlocks)
                if (n->isHtml(b)) return n;
        return nullptr;
    }
    // A triple-click: the paragraph there (the runs in the same block, either side).
    void paragraphAround(const TextSpot& at) {
        const web::Node* block = blockOf(layout_.ops[at.op].node);
        size_t first = at.op, last = at.op;
        const auto same = [&](size_t i) {
            const web::PaintOp& op = layout_.ops[i];
            return !inReach(i) || blockOf(op.node) == block;
        };
        while (first > 0 && same(first - 1)) --first;
        while (last + 1 < layout_.ops.size() && same(last + 1)) ++last;
        while (first < at.op && !inReach(first)) ++first;
        while (last > at.op && !inReach(last)) --last;
        sel_anchor_ = TextSpot{first, 0};
        sel_focus_ = TextSpot{last, layout_.ops[last].text.size()};
    }
    // Where it's lit: a piece of each run in it.
    void selectionChanged() {
        sel_gen_ = layout_gen_;
        sel_pieces_.clear();
        if (sel_anchor_ && sel_focus_) {   // (an empty one too: a drag's just begun)
            const TextSpot from = std::min(*sel_anchor_, *sel_focus_), to = std::max(*sel_anchor_, *sel_focus_);
            sel_runs_ = {SelRun{layout_.ops[from.op].text, layout_.ops[from.op].x, layout_.ops[from.op].y},
                         SelRun{layout_.ops[to.op].text, layout_.ops[to.op].x, layout_.ops[to.op].y}};
            if (sel_host_) sel_places_ = {SelPlace{layout_.ops[from.op].node, placeOfSpot(from)}, SelPlace{layout_.ops[to.op].node, placeOfSpot(to)}};
        }
        if (sel_anchor_ && sel_focus_ && !(*sel_anchor_ == *sel_focus_)) {
            const TextSpot from = std::min(*sel_anchor_, *sel_focus_), to = std::max(*sel_anchor_, *sel_focus_);
            for (size_t i = from.op; i <= to.op && i < layout_.ops.size(); ++i) {
                const web::PaintOp& op = layout_.ops[i];
                if (!inReach(i)) continue;
                const size_t b0 = i == from.op ? std::min(from.byte, op.text.size()) : 0;
                const size_t b1 = i == to.op ? std::min(to.byte, op.text.size()) : op.text.size();
                if (b1 <= b0) continue;
                const float x = op.x + (b0 ? measurer_.width(std::string_view(op.text).substr(0, b0), op.font) : 0);
                const float w = b0 == 0 && b1 == op.text.size() ? op.w : measurer_.width(std::string_view(op.text).substr(b0, b1 - b0), op.font);
                if (w > 0) sel_pieces_.push_back({i, x, w});
            }
        }
        repaint();
    }
    // To where sel_places_ are now, if they're shown.
    bool selectPlaces(bool forward, bool caret) {
        const auto b = spotOfPlace(sel_places_[0].node, sel_places_[0].at, false), e = caret ? b : spotOfPlace(sel_places_[1].node, sel_places_[1].at, true);
        if (!b || !e) return false;
        sel_anchor_ = forward ? b : e;
        sel_focus_ = forward ? e : b;
        return true;
    }
    // Laid out again (a field let go of, a picture come): the first and last runs selected
    // are found again (the same text, where they were); if one's gone, so is the selection.
    void checkSelection() {
        if (sel_gen_ == layout_gen_) return;
        if (sel_empty_) {   // (written in since, by a script?)
            sel_gen_ = layout_gen_;
            const auto [first, last] = reachEnds();
            if (!first) return;
            sel_empty_ = false;
            sel_anchor_ = sel_focus_ = first;
            return selectionChanged();
        }
        if (sel_away_) {
            sel_gen_ = layout_gen_;
            if (!selectPlaces(sel_forward_, sel_caret_)) return;
            sel_away_ = false;
            return selectionChanged();
        }
        if (!sel_anchor_) return;
        const TextSpot a = *sel_anchor_, b = sel_focus_ ? *sel_focus_ : a;
        const bool forward = !(b < a);
        TextSpot from = std::min(a, b), to = std::max(a, b);
        const auto find = [&](const SelRun& r, size_t near) -> std::optional<size_t> {
            std::optional<size_t> best;
            for (size_t i = 0; i < layout_.ops.size(); ++i) {
                const web::PaintOp& op = layout_.ops[i];
                if (!inReach(i) || op.text != r.text || std::abs(op.x - r.x) > 0.5f || std::abs(op.y - r.y) > 0.5f) continue;
                if (!best || (i > near ? i - near : near - i) < (*best > near ? *best - near : near - *best)) best = i;
            }
            return best;
        };
        const auto f = find(sel_runs_[0], from.op), t = find(sel_runs_[1], to.op);
        if (f && t && *f <= *t) {
            from.op = *f;
            to.op = *t;
            sel_anchor_ = forward ? from : to;
            sel_focus_ = forward ? to : from;
            selectionChanged();
            return;
        }
        if (sel_host_) {   // (an editable box's text moves as it's edited: it's found by where it is in that)
            sel_forward_ = forward;
            sel_caret_ = from == to;
            if (selectPlaces(sel_forward_, sel_caret_)) return selectionChanged();
            // (Its frame's text isn't put in again yet, or a script's changing it: once it's back.)
            sel_away_ = true;
            sel_gen_ = layout_gen_;
        }
        sel_anchor_.reset();
        sel_focus_.reset();
        sel_pieces_.clear();
    }

    [[nodiscard]] web::FontSpec fontFor(const web::ComputedStyle& st) const {
        web::FontSpec f;
        f.size = st.font_size;
        f.weight = st.font_weight;
        f.italic = st.italic;
        f.family = st.font_family;
        return f;
    }

    // Text as find compares it: ASCII letters lower case, any run of spaces (or no-break
    // spaces) one space. `at`, if given, has for each byte put out the byte it came of.
    static void foldInto(std::string& out, std::string_view text, std::vector<uint32_t>* at = nullptr) {
        for (size_t i = 0; i < text.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(text[i]);
            const bool nbsp = c == 0xC2 && i + 1 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0xA0;
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || nbsp) {
                if (out.empty() || out.back() != ' ') {
                    out.push_back(' ');
                    if (at) at->push_back(static_cast<uint32_t>(i));
                }
                if (nbsp) ++i;
                continue;
            }
            out.push_back(c < 0x80 ? static_cast<char>(std::tolower(c)) : static_cast<char>(c));
            if (at) at->push_back(static_cast<uint32_t>(i));
        }
    }

    void ensureFound() {
        if (find_gen_ != layout_gen_ || find_ops_ != layout_.ops.size()) findAgain();
    }

    // The matches in the page as laid out now: its text runs in the order they're drawn, as
    // one text (a run that goes on where the last one stopped joined to it, and one that goes on
    // with a word broken at a line's end, others with a space between), so "free software" is found across "free <b>software</b>".
    void findAgain() {
        find_gen_ = layout_gen_;
        find_ops_ = layout_.ops.size();
        find_pieces_.clear();
        find_count_ = 0;
        if (find_query_.empty()) {
            find_current_ = 0;
            return;
        }
        std::string all;
        std::vector<uint32_t> byte;   // for each of all's bytes: the byte of its run it came of
        std::vector<uint32_t> run;    // and the run (an index into runs)
        struct Run { size_t op; int pin; };
        std::vector<Run> runs;
        std::vector<int> pins;
        float last_right = 0, last_y = 0;
        for (size_t i = 0; i < layout_.ops.size(); ++i) {
            const web::PaintOp& op = layout_.ops[i];
            if (op.kind == web::PaintKind::PinBegin) pins.push_back(op.pin);
            else if (op.kind == web::PaintKind::PinEnd) { if (!pins.empty()) pins.pop_back(); }
            if (op.kind != web::PaintKind::Text || op.text.empty()) continue;
            // (Broken off in the middle of a word, it goes on there on the next line.)
            const bool broken = !runs.empty() && op.y > last_y && (op.join == web::LineJoin::Inside || op.join == web::LineJoin::Hyphen);
            const bool goes_on = broken || (!runs.empty() && std::abs(op.y - last_y) < 1 && std::abs(op.x - last_right) < 2);
            if (broken && op.join == web::LineJoin::Hyphen && !all.empty() && all.back() == '-') {
                all.pop_back();
                byte.pop_back();
                run.pop_back();
            }
            if (!goes_on && !all.empty() && all.back() != ' ') {
                all.push_back(' ');
                byte.push_back(static_cast<uint32_t>(layout_.ops[runs.back().op].text.size()));
                run.push_back(static_cast<uint32_t>(runs.size() - 1));
            }
            runs.push_back({i, pins.empty() ? -1 : pins.back()});
            const size_t from = all.size();
            foldInto(all, op.text, &byte);
            if (from && all.size() > from && all[from] == ' ' && all[from - 1] == ' ') {   // (one space, not two)
                all.erase(from, 1);
                byte.erase(byte.begin() + static_cast<std::ptrdiff_t>(from));
            }
            run.resize(all.size(), static_cast<uint32_t>(runs.size() - 1));
            last_right = op.x + op.w;
            last_y = op.y;
            if (all.size() > (8u << 20)) break;   // (8 MB of text is plenty)
        }
        constexpr size_t kMaxMatches = 1000;
        for (size_t at = all.find(find_query_); at != std::string::npos && find_count_ < kMaxMatches;
             at = all.find(find_query_, at + find_query_.size())) {
            const size_t end = at + find_query_.size();
            // A piece in each run it's in.
            for (size_t k = at; k < end;) {
                const uint32_t r = run[k];
                size_t j = k;
                while (j < end && run[j] == r) ++j;
                const web::PaintOp& op = layout_.ops[runs[r].op];
                const size_t b0 = std::min<size_t>(byte[k], op.text.size());
                size_t b1 = j < all.size() && run[j] == r ? byte[j] : op.text.size();
                b1 = std::clamp(b1, b0, op.text.size());
                const float x = op.x + measurer_.width(std::string_view(op.text).substr(0, b0), op.font);
                const float w = measurer_.width(std::string_view(op.text).substr(b0, b1 - b0), op.font);
                if (w > 0) find_pieces_.push_back({runs[r].op, x, w, find_count_, runs[r].pin});
                k = j;
            }
            ++find_count_;
        }
        if (find_current_ >= find_count_) find_current_ = 0;
    }

    // The current match brought into view, if it's not (not one that stays put on the screen).
    void scrollToFound() {
        find_scroll_ = false;
        for (const FindPiece& p : find_pieces_) {
            if (p.match != find_current_) continue;
            const web::PaintOp& op = layout_.ops[p.op];
            if (p.pin >= 0) {
                if (!pinAt(p.pin) || !pinAt(p.pin)->scroller) return;
                const web::Pin in = *pinAt(p.pin);
                const auto now = scrolledBox(in.scroller);
                if (now && (op.y - in.y < now->at.y || op.y + op.h - in.y > now->at.y + in.h)) scrollBox(in.scroller, now->at.x, op.y - in.y - in.h / 3);
                return;
            }
            const float view = std::max(100.0f / g_zoom, pageWindowSize().second - viewportTop());
            const float top = scrollY();
            showAcross(p.x, p.w);
            if (op.y >= top + 8 && op.y + op.h <= top + view - 8) return;
            scrollTo(std::max(0.0f, op.y - view / 3));
            return;
        }
    }

    struct PopupGeometry {
        float x = 0, y = 0, w = 0, h = 0, row_h = 0;
        int rows = 0;
        web::FontSpec font;
    };
    [[nodiscard]] PopupGeometry popupGeometry() const {
        PopupGeometry g;
        if (!popup_) return g;
        const web::ElementBox* b = nullptr;
        const web::ComputedStyle* st = nullptr;
        float fx = 0, fy = 0;   // (a frame's: where the frame is)
        if (const Frame* f = popup_page_ && popup_page_ != page_.get() ? frameFor(popup_page_) : nullptr) {
            for (const web::ElementBox& e : f->boxes)
                if (e.node == popup_) b = &e;
            st = f->styles ? f->styles->styleOf(popup_) : nullptr;
            fx = f->x;
            fy = f->y;
        } else {
            for (const web::ElementBox& e : layout_.boxes)
                if (e.node == popup_) b = &e;
            st = styles_ ? styles_->styleOf(popup_) : nullptr;
        }
        if (!b || !st) return g;
        g.font = fontFor(*st);
        g.row_h = std::ceil(st->font_size * 1.4f);
        const int count = static_cast<int>(web::optionsOf(popup_).size());
        g.rows = std::min(count - popup_first_, kPopupRows);
        if (g.rows <= 0) return g;
        g.x = fx + b->x;
        g.y = fy + b->y + b->h;
        g.w = b->w;
        g.h = g.row_h * static_cast<float>(g.rows) + 2;
        return g;
    }

    void paintPopup(fbx::xrender::DisplayList& dl, Offset at) {
        PopupGeometry g = popupGeometry();
        if (!g.rows) return;
        const std::vector<const web::Node*> options = web::optionsOf(popup_);
        for (int i = 0; i < g.rows; ++i)
            g.w = std::max(g.w, measurer_.width(web::optionLabel(options[static_cast<size_t>(popup_first_ + i)]), g.font) + 16);
        const float x = g.x + at.x_, y = g.y + at.y_;
        fill(dl, x, y, g.w, g.h, {0x76, 0x76, 0x76, 255});
        fill(dl, x + 1, y + 1, g.w - 2, g.h - 2, {255, 255, 255, 255});
        for (int i = 0; i < g.rows; ++i) {
            const int index = popup_first_ + i;
            const float ry = y + 1 + g.row_h * static_cast<float>(i);
            const bool lit = index == popup_highlight_;
            const bool disabled = options[static_cast<size_t>(index)]->attr("disabled") != nullptr;
            if (lit) fill(dl, x + 1, ry, g.w - 2, g.row_h, {0x00, 0x75, 0xff, 255});
            web::PaintOp op;
            op.kind = web::PaintKind::Text;
            op.font = g.font;
            op.text = web::optionLabel(options[static_cast<size_t>(index)]);
            op.color = lit ? web::Color{255, 255, 255, 255} : disabled ? web::Color{0x99, 0x99, 0x99, 255} : web::Color{0, 0, 0, 255};
            const float baseline_top = ry + (g.row_h - (measurer_.ascent(g.font) + measurer_.descent(g.font))) / 2;
            text(dl, op, x + 6, baseline_top + measurer_.ascent(g.font) - 0.8f * g.font.size);
        }
    }

    [[nodiscard]] float viewportTop() const { return g_bars / g_zoom; }   // (in the page's pixels)

    RenderNode* parentNode() const { return parent_.lock().get(); }

    // The page styled for a viewport this size. A stylesheet linked since the page came
    // (a script's, or a preload turned into one) is put in `missing`, to be fetched and
    // the page styled again when it's here.
    web::StyledDocument::SheetLoader sheetLoader(std::vector<std::string>& missing) {
        const Page& page = *page_;
        return [&page, &missing](const std::string& href) {
            std::string url = web::resolveUrl(page.base, href);
            const auto it = page.sheets.find(url);
            if (it == page.sheets.end()) {
                if (!page.sheets_requested.count(url)) missing.push_back(std::move(url));
                return std::string{};
            }
            return it->second;
        };
    }

    std::unique_ptr<web::StyledDocument> makeStyles(float width, float height, std::vector<std::string>& missing) {
        const Page& page = *page_;
        // The last styles, for what's unchanged: not another page's, nor, once fonts have
        // come since, ones worked out from a font's measure.
        // (Since fonts came: those measured from a font are styled again, the rest kept.)
        const web::StyledDocument* before = page_changed_ ? nullptr : restyled_ ? restyled_.get() : styles_.get();
        const web::css::MediaContext media{width, height, &container_sizes_, fonts_epoch_};
        const auto ch = [this](const web::ComputedStyle& s) { return web::chWidth(measurer_, s); };
        // Nothing but some elements' style attributes since: those, and what's in them.
        std::vector<const web::Node*> style_attributes, attributes;
        bool other = std::exchange(styles_other_, false) || !page_->script;
        bool sheets = false;   // a style sheet's element put in or taken out, as well
        if (page_->script && page_->script->takeChanges(style_attributes, attributes, &sheets)) other = true;
        // A sheet's <link> or <style> changed by a script (its media made "all" once it's
        // loaded: julialang.org's Google Fonts and JuliaMono): its @font-face rules may be
        // in force now, or not.
        if (page_->script && (other || sheets)) fonts_recheck_ = true;
        hidden_checked_ = 0;
        // (Styled for a script's question in between: whether what was taken could show.)
        const bool came = std::exchange(content_came_, false);
        if (other || came || sheets || !style_attributes.empty() || !before || !allHidden(attributes, 0, *before)) shown_changed_ = true;
        std::unique_ptr<web::StyledDocument> made;
        styles_paint_only_ = false;
        if (!other && before) {
            made = sheets ? web::StyledDocument::withSheets(style_attributes, attributes, *page.doc, media, sheetLoader(missing), ch, &page_->forms, *before)
                          : web::StyledDocument::withStyleAttributes(style_attributes, attributes, *page.doc, media, sheetLoader(missing), ch, &page_->forms, *before);
            if (made) ++perf_.styled_parts;
        }
        if (other || came || sheets || !attributes.empty()) content_as_laid_out_ = false;
        if (!made) made = std::make_unique<web::StyledDocument>(*page.doc, media, sheetLoader(missing), ch, &page_->forms, before);
        // (For the next layout: what may not be as it was at the last.)
        if (other || came || sheets || !made->styledAnew() || layout_changes_.in.size() + layout_changes_.styled.size() > 20000) layout_changes_.all = true;
        if (!layout_changes_.all) {
            for (const auto* list : {&style_attributes, &attributes}) layout_changes_.in.insert(layout_changes_.in.end(), list->begin(), list->end());
            layout_changes_.styled.insert(layout_changes_.styled.end(), made->styledAnew()->begin(), made->styledAnew()->end());
        }
        // What changed starts moving; what's moving is laid over them.
        if (animates()) animator_.styled(*made, before, seconds());
        // Only style attributes, and everything still shown as it was (nothing gains or loses a
        // box): maybe only how it's painted has changed (repaintPage checks each box).
        if (made && before && before == styles_.get() && !other && !came && attributes.empty() && !style_attributes.empty())
            styles_paint_only_ = web::showsAsBefore(style_attributes, *before, *made);
        return made;
    }
    bool styles_paint_only_ = false;   // the styles last made may differ only in how things are painted
    // A script's question about one element's style, the page having changed since it was
    // styled: just that element and its ancestors styled (the rest stays to do, stale_).
    // False when that can't be: then the whole page is.
    const web::StyledDocument* unchangedStyles(const web::Node* n) const {
        if (styles_other_ || fonts_changed_ || page_changed_ || !page_ || !page_->script) return nullptr;
        const web::StyledDocument* previous = restyled_ ? restyled_.get() : styles_.get();
        const std::vector<const web::Node*>* changed = page_->script->onlyStyleAttributes();
        if (!previous || !changed || previous->hasShadowTrees() || previous->asksStyleAttributes()) return nullptr;
        for (const web::Node* p = n; p; p = p->parent) {
            if (std::find(changed->begin(), changed->end(), p) != changed->end()) return nullptr;
            if (!p->parent && p->type != web::NodeType::Document) return nullptr;   // (not in the page)
        }
        return previous;
    }
    bool styleChainForScript(const web::Node* n) {
        if (laid_out_width_ <= 0 || !page_ || !page_->doc || fonts_changed_) return false;
        const web::StyledDocument* previous = restyled_ ? restyled_.get() : styles_.get();
        if (!previous) return false;
        ++perf_.script_chains;
        std::vector<std::string> missing;
        auto chain = web::StyledDocument::chainOf(n, *page_->doc, web::css::MediaContext{laid_out_width_, laid_out_height_, &container_sizes_, fonts_epoch_},
                                                  sheetLoader(missing),
                                                  [this](const web::ComputedStyle& s) { return web::chWidth(measurer_, s); },
                                                  &page_->forms, previous,
                                                  !styles_other_ && page_->script && page_->script->onlyStyleAttributes(),
                                                  !styles_other_ && page_->script ? page_->script->onlyStyleAttributes() : nullptr,
                                                  !styles_other_ && page_->script && page_->script->sameSheets());
        if (!missing.empty()) return false;
        // What starts moving does so from its style as it's asked for now: styled whole.
        if (animates()) {
            if (animator_.wouldStart(*chain, *previous)) return false;
            animator_.cover(*chain);
        }
        chain_styles_ = std::move(chain);
        return true;
    }

    // All a layout depends on besides styles and attributes: the tree and its text, which
    // images are here, and what's in the form controls.
    // (`attributes`: and with what styles depend on too. The same then, nothing has changed.)
    [[nodiscard]] uint64_t contentPrint(bool attributes) const {
        const auto [plain, full] = contentPrints(attributes);
        return attributes ? full : plain;
    }
    template <class Mix, class Common>
    // The tree's part of contentPrints: `common` mixed into both, `mix` into the full's (f).
    void treePrint(uint64_t& f, bool both, const Mix& mix, const Common& common) const {
        std::vector<const web::Node*> todo{page_->doc->root()};
        while (!todo.empty()) {
            const web::Node* n = todo.back();
            todo.pop_back();
            common(reinterpret_cast<uintptr_t>(n));
            if (n->type == web::NodeType::Text) common(std::hash<std::string>{}(n->data));
            if (n->shadow_root) todo.push_back(n->shadow_root);
            if (both) {
                for (const web::Attribute& a : n->attrs) {
                    mix(f, std::hash<std::string>{}(a.name));
                    mix(f, std::hash<std::string>{}(a.value));
                }
                for (const web::SheetText& css : n->rare().adopted_css) mix(f, std::hash<web::SheetText>{}(css));
                if (n->own_rules) mix(f, 0x5EE7);
                mix(f, n->state());
            }
            common(n->children.size());
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
    }
    mutable std::optional<std::pair<uint64_t, uint64_t>> tree_print_;   // (contentPrints, while script_asking_)
    bool script_asking_ = false;
    // Both (`both` false: the one without attributes only), from one walk of the tree: a
    // layout records both, and on a big page each walk took most of a millisecond.
    [[nodiscard]] std::pair<uint64_t, uint64_t> contentPrints(bool both) const {
        ++perf_.prints;
        Timed timed{perf_.on, perf_.print_ms};
        uint64_t h = 1469598103934665603ull, f = h;
        const auto mix = [](uint64_t& x, uint64_t v) { x = (x ^ v) * 0x9E3779B97F4A7C15ull; x ^= x >> 29; };
        // The tree's part: walked once in a script's question (refreshForScript), which no
        // script or parsing can change while it's answered.
        // (Its first, without attributes, is the same either way.)
        if (tree_print_ && script_asking_) {
            h = tree_print_->first;
            if (both) f = tree_print_->second;
        } else {
            // (Both while a script asks: the other is wanted next.)
            const bool all = both || script_asking_;
            treePrint(f, all, mix, [&](uint64_t v) {
                mix(h, v);
                if (all) mix(f, v);
            });
            if (script_asking_) tree_print_.emplace(h, f);
        }
        return restPrints(both, h, f);
    }
    // The rest of contentPrints, besides the tree.
    [[nodiscard]] std::pair<uint64_t, uint64_t> restPrints(bool both, uint64_t h = 0, uint64_t f = 0) const {
        const auto mix = [](uint64_t& x, uint64_t v) { x = (x ^ v) * 0x9E3779B97F4A7C15ull; x ^= x >> 29; };
        const auto common = [&](uint64_t v) {
            mix(h, v);
            if (both) mix(f, v);
        };
        if (both) mix(f, page_->sheets.size());
        common(page_->images.size());
        common(page_->failed_images.size());
        common(page_->requested.size() >= kMaxImages);
        common(page_->forms.version);
        if (both) {
            mix(f, reinterpret_cast<uintptr_t>(page_->forms.hovered));
            mix(f, reinterpret_cast<uintptr_t>(page_->forms.pressed));
        }
        common(reinterpret_cast<uintptr_t>(page_->forms.focused));
        common(page_->forms.caret);
        // Its frames' controls: what's ticked, typed and focused in them.
        for (const auto& [iframe, frame] : frames_)
            if (frame.page) {
                common(frame.page->forms.version);
                common(reinterpret_cast<uintptr_t>(frame.page->forms.focused));
                common(frame.page->forms.caret);
            }
        return {h, f};
    }

    bool containersChanged() {
        const auto& list = styles_->containers();
        if (list.empty() && container_sizes_.empty()) return false;
        const std::unordered_set<const web::Node*> which(list.begin(), list.end());
        web::css::ContainerSizes sizes;
        for (const web::ElementBox& b : layout_.boxes) {
            if (!which.count(b.node)) continue;
            const web::ComputedStyle* s = styles_->styleOf(b.node);
            if (!s) continue;
            float w = b.w, h = b.h;
            for (int i : {1, 3}) w -= s->border_width[i] + (s->padding[i].hasPercent() ? 0 : s->padding[i].px);
            for (int i : {0, 2}) h -= s->border_width[i] + (s->padding[i].hasPercent() ? 0 : s->padding[i].px);
            // (Heights only where they count: those of inline-size containers come of what's in them.)
            sizes.emplace(b.node, std::pair{std::max(0.0f, w), s->container_type == 2 ? std::max(0.0f, h) : 0.0f});
        }
        if (sizes == container_sizes_) return false;
        container_sizes_ = std::move(sizes);
        styles_other_ = true;
        return true;
    }

    void relayout(float width, float height, bool for_script = false) {
        asked_gen_ = change_gen_;
        reach_ = -1;
        ++perf_.layouts;
        Timed timed{perf_.on, perf_.layout_ms};
        if (!page_ || !page_->doc) {
            layout_ = {};
            scrolled_.clear();
            frame_pins_.clear();
            shiftPins(0);
            text_y_.clear();
            return;
        }
        const Page& page = *page_;
        if (!states_only_ && !animate_only_ && width == laid_out_for_w_ && height == laid_out_for_h_ && onlyHiddenChanged()) {
            ++perf_.hidden_only;
            paint_only_ = false;
            return;
        }
        std::vector<std::string> missing_sheets;
        bool paint_only = animate_only_ && paint_only_ && styles_ && !restyled_ && width == laid_out_for_w_ && height == laid_out_for_h_;
        // (Only what's moving has changed since the last layout: which elements, if that's known.)
        const bool animated_only = paint_only;
        std::optional<std::vector<std::pair<const web::Node*, int>>> moved = animator_.takeChanged();
        const bool same_size = width == laid_out_for_w_ && height == laid_out_for_h_;
        paint_only_ = false;
        if (animate_only_ && styles_ && !restyled_ && width == laid_out_for_w_ && height == laid_out_for_h_) {
            // Only time has passed: the styles stand, with what's moving laid over them.
        } else
        // Styled already for a script's getComputedStyle, and nothing's changed since.
        if (restyled_ && restyled_gen_ == change_gen_ && width == restyled_w_ && height == restyled_h_) {
            styles_ = std::move(restyled_);
            missing_sheets = std::move(restyled_missing_);
        } else {
            Timed styled{perf_.on, perf_.layout_style_ms};
            styles_ = makeStyles(width, height, missing_sheets);
            paint_only = paint_only || (styles_paint_only_ && same_size && missing_sheets.empty());
            styles_paint_only_ = false;
        }
        const bool same = states_only_ && !fonts_changed_ && keepsLayouts() && styles_unbroken_ && styles_->allKept() && missing_sheets.empty() &&
                          width == laid_out_for_w_ && height == laid_out_for_h_ && prints_taken_ && contentPrint(false) == laid_out_print_;
        states_only_ = false;
        animate_only_ = false;
        restyled_.reset();
        restyled_missing_.clear();
        if (same) {
            stale_ = false;
            chain_styles_.reset();
            return;
        }
        stale_ = false;   // styled whole now
        chain_styles_.reset();
        const bool fonts_changed_before = fonts_changed_ || page_changed_;
        fonts_changed_ = page_changed_ = false;
        const web::StyledDocument& styles = *styles_;
        const bool recheck = std::exchange(fonts_recheck_, false) && page.fonts_known;
        if (!page.fonts_known || recheck) {
            std::vector<web::WebFontFace> faces = styles.fontFaces();
            // Those in a <style> are still relative to the page.
            for (web::WebFontFace& f : faces)
                for (std::string& src : f.sources) src = web::resolveUrl(page.base, src);
            if (!page.fonts_known || faces != page.fonts_seen) {
                page_->fonts_known = true;
                page_->fonts_seen = faces;
                static const bool debug_fonts = std::getenv("XWEB_DEBUG_FONTS") != nullptr;
                if (debug_fonts) std::fprintf(stderr, "[font] the page's faces: %zu\n", faces.size());
                web::setPageWebFonts(std::move(faces));
                if (on_fonts_) on_fonts_(page_, web::wantedWebFonts(*page.doc, styles));
            }
        }
        if (fonts_changed_before || !same_size) layout_state_.reset();
        // Asked by a script, what's drawn waits for the next frame (finishPainting), unless
        // it's been a while: what it draws is what has pictures fetched.
        static const bool whole = std::getenv("XWEB_NO_PLACES_ONLY") != nullptr;
        const bool places_only = for_script && !whole && keepsLayouts() && std::chrono::steady_clock::now() - painted_at_ < std::chrono::milliseconds(100);
        std::optional<web::PageLayout> again;
        // The page's ops with its frames' in, as last drawn: what's painted again put into
        // them, if that's all there is to do (patchDrawn).
        Drawn drawn;
        // The page as last painted (its frames' ops not in it): what's unchanged is taken from
        // it, and a change to some boxes' decoration alone is painted into it, those only.
        web::PageLayout previous;
        const bool paint_again = paint_only && !fonts_changed_before && keepsLayouts();
        if (keepsLayouts()) {
            previous = std::move(layout_);
            if (paint_again && animated_only && !places_only && !unpainted_ && !frames_dirty_) {
                drawn.count = previous.ops.size();
                drawn.images = previous.images_wanted;
                drawn.images_at = previous.images_wanted_at;
            }
            if (own_ops_) {
                drawn.ops = std::move(previous.ops);
                previous.ops = std::move(*own_ops_);
                previous.images_wanted.resize(std::min(previous.images_wanted.size(), own_images_));
                previous.images_wanted_at.resize(std::min(previous.images_wanted_at.size(), own_images_));
                own_ops_.reset();
            }
        }
        if (paint_again) {
            std::vector<web::StyleChange> changed;
            if (animated_only && moved)
                for (const auto& [node, pseudo] : *moved) changed.push_back({node, pseudo});
            again = web::repaintPage(*page.doc, styles, measurer_, &images_, width, height, &page_->forms, layout_state_, &previous, places_only,
                                     animated_only && moved ? &changed : nullptr);
        }
        if (again) {
            layout_ = std::move(*again);
            ++perf_.repaints;
        } else {
            // What's laid over what moves, and moved then, comes and goes by itself; and
            // pictures and controls are looked for everywhere when any may have changed.
            const uint64_t rest = restPrints(true).second;
            std::vector<const web::Node*> moving = animator_.moving();
            if (rest != laid_out_rest_print_) layout_changes_.all = true;
            for (const auto* list : {&moving, &laid_out_moving_}) layout_changes_.in.insert(layout_changes_.in.end(), list->begin(), list->end());
            laid_out_rest_print_ = rest;
            laid_out_moving_ = std::move(moving);
            layout_state_.changes = std::move(layout_changes_);
            layout_changes_.clear();
            sayFileWords();
            layout_ = web::layoutPage(*page.doc, styles, measurer_, &images_, width, height, &page_->forms, &layout_state_, places_only, &previous);
        }
        styles_unbroken_ = true;
        // Text a script put in since the fonts were asked for, in one nothing used before
        // (apple.com's country menu: its check mark and arrow are in an icon font).
        if (on_fonts_)
            if (std::vector<web::WebFontFace> missing = web::takeMissingWebFonts(); !missing.empty()) on_fonts_(page_, std::move(missing));
        // Containers laid out otherwise than they were styled by: again, by their sizes now
        // (and by those that come of it, but not for ever).
        if (container_rounds_ < 3 && containersChanged()) {
            ++container_rounds_;
            relayout(width, height, for_script);
            container_rounds_ = 0;
            return;
        }
        laid_out_for_w_ = width;
        laid_out_for_h_ = height;
        // (Only what's moving changed: the content is as it was. Were it not, the print kept
        // says so, as a fresh one would.)
        // (Laid out for a script again and again, and each time something had changed: not
        // taken, but now and then to see if it's still so. Without it, all that's lost is that
        // a change that comes to nothing is laid out as any other. 11st.co.kr's carousels had
        // the whole page looked at 25 times as it opened, to say so each time.)
        if (!(animated_only && again)) {
            prints_taken_ = !for_script || prints_vain_ < 4 || ++prints_skipped_ % 8 == 0;
            if (prints_taken_) std::tie(laid_out_print_, laid_out_full_print_) = contentPrints(true);
        }
        shown_changed_ = false;
        content_as_laid_out_ = true;
        ++layout_gen_;
        // (What it observes looked at again: when the loop next comes round.)
        if (page_->script && page_->script->laidOut()) XApplication::wakeIn(0);
        keepScrolled();
        computed_cache_.clear();
        computed_values_.clear();
        if (again && drawn.count && patchDrawn(drawn)) return;
        if (!missing_sheets.empty() && on_sheets_) {
            for (const std::string& url : missing_sheets) page_->sheets_requested.insert(url);
            on_sheets_(page_, std::move(missing_sheets));
        }
        unpainted_ = layout_.places_only;
        if (unpainted_) own_ops_.reset();
        else painted();
    }
    // What was drawn before an animation's step.
    struct Drawn {
        size_t count = 0;                // how many ops (0: not to be patched)
        std::vector<web::PaintOp> ops;   // them, if some are its frames' (else they're layout_'s)
        std::vector<std::string> images;   // what they wanted, its frames' too
        std::vector<std::pair<float, float>> images_at;
    };
    // An animation's step that painted only some of the page's ops again, where they were
    // (PageLayout::patched): just those put into what was drawn, the rest and the frames as
    // they are. (naver.com's turning ring had 3350 ops copied, its frames put in and all its
    // text placed, 16 times a second.) False: something else is to be done; layout_ as it was.
    bool patchDrawn(Drawn& drawn) {
        static const bool off = std::getenv("XWEB_NO_PATCH_DRAWN") != nullptr;
        if (off || !layout_.patched || layout_.places_only || frames_dirty_ || text_y_.size() != drawn.count) return false;
        const bool framed = !drawn.ops.empty();
        if (framed ? own_at_.size() != layout_.ops.size() : layout_.ops.size() != drawn.count) return false;
        for (const auto& [from, count] : layout_.patched_ops)
            for (size_t i = from; i < from + count; ++i) {
                if (layout_.ops[i].kind == web::PaintKind::Image && layout_.ops[i].text == web::kFrameSource) return false;   // (a frame moved)
                if (framed && own_at_[i] >= drawn.count) return false;
            }
        const std::vector<std::pair<size_t, size_t>> patched = std::move(layout_.patched_ops);
        layout_.patched_ops.clear();
        if (framed) {
            own_ops_ = std::move(layout_.ops);
            layout_.ops = std::move(drawn.ops);
        }
        layout_.images_wanted = std::move(drawn.images);
        layout_.images_wanted_at = std::move(drawn.images_at);
        // (What's kept of the other ops for drawing them stands: layout_gen_ was one less.)
        const bool memo = op_memo_gen_ + 1 == layout_gen_ && op_memo_.size() == layout_.ops.size();
        if (memo) op_memo_gen_ = layout_gen_;
        for (const auto& [from, count] : patched)
            for (size_t i = from; i < from + count; ++i) {
                const size_t at = framed ? own_at_[i] : i;
                if (framed) layout_.ops[at] = (*own_ops_)[i];
                if (memo) op_memo_[at] = {};
                text_y_[at] = textTop(layout_.ops[at]);
            }
        unpainted_ = false;
        painted_at_ = std::chrono::steady_clock::now();
        ++perf_.patched;
        static const bool check = std::getenv("XWEB_CHECK_LAYOUT") != nullptr;
        if (check) checkDrawn();
        return true;
    }
    // XWEB_CHECK_LAYOUT=1: what patchDrawn made compared with the page's ops put together afresh.
    void checkDrawn() {
        const std::vector<std::string> images = layout_.images_wanted;
        std::vector<web::PaintOp> ops = own_ops_ ? *own_ops_ : layout_.ops;
        size_t frames_drawn = 0, differ = 0;
        const std::vector<web::Pin> pins = std::exchange(frame_pins_, {});
        if (own_ops_) ops = spliceInto(std::move(ops), page_, 0, 0, 0, frames_drawn);
        frame_pins_ = pins;
        layout_.images_wanted = images;
        for (size_t i = 0; i < std::min(ops.size(), layout_.ops.size()); ++i) {
            const web::PaintOp &a = ops[i], &b = layout_.ops[i];
            differ += a.kind != b.kind || a.x != b.x || a.y != b.y || a.w != b.w || a.h != b.h || a.text != b.text || !(a.color == b.color) || a.node != b.node || a.gradient != b.gradient ||
                      a.box != b.box || a.opacity != b.opacity || a.transform.a != b.transform.a || a.transform.e != b.transform.e || a.transform.f != b.transform.f || text_y_[i] != textTop(a);
        }
        std::fprintf(stderr, "[keep] put in place: %zu of %zu differ%s\n", differ, layout_.ops.size(), ops.size() == layout_.ops.size() ? "" : " (not as many)");
    }

    // The layout made for a script's question, what's drawn of it worked out: before it's
    // drawn, or something in what's drawn is asked for. (The page as it was then: a change
    // since has it laid out again first.)
    void finishPainting() {
        if (!unpainted_ || !page_ || !page_->doc || !styles_) return;
        unpainted_ = false;
        Timed timed{perf_.on, perf_.layout_ms};
        std::optional<web::PageLayout> whole = web::repaintPage(*page_->doc, *styles_, measurer_, &images_, laid_out_for_w_, laid_out_for_h_, &page_->forms, layout_state_);
        static const bool check = std::getenv("XWEB_CHECK_LAYOUT") != nullptr;
        if (check && whole) {
            size_t differ = whole->boxes.size() != layout_.boxes.size() || whole->height != layout_.height;
            for (size_t i = 0; i < std::min(whole->boxes.size(), layout_.boxes.size()); ++i) {
                const web::ElementBox &a = whole->boxes[i], &b = layout_.boxes[i];
                differ += a.node != b.node || a.x != b.x || a.y != b.y || a.w != b.w || a.h != b.h || a.pin != b.pin || a.lw != b.lw;
            }
            std::fprintf(stderr, "[keep] places: %zu of %zu differ\n", differ, whole->boxes.size());
        }
        if (whole) layout_ = std::move(*whole);
        else layout_ = web::layoutPage(*page_->doc, *styles_, measurer_, &images_, laid_out_for_w_, laid_out_for_h_, &page_->forms, &layout_state_);
        ++layout_gen_;
        keepScrolled();
        painted();
    }
    bool unpainted_ = false;
    std::chrono::steady_clock::time_point painted_at_{};
    // What's drawn has been worked out (layout_.ops): its frames' put in, its pictures
    // asked for.
    void painted() {
        reach_ = -1;   // (its lines are there now)
        painted_at_ = std::chrono::steady_clock::now();
        const Page& page = *page_;
        spliceFrames();
        // Those shown first, then the nearest (a carousel's 96 slides, its two shown the 35th
        // and 36th: 11st.co.kr's were asked for in order, four at a time, seconds apart).
        std::vector<std::pair<float, std::string>> by_distance;
        {
            const float win_h = pageWindowSize().second;
            // (On the screen: the page's y plus where it is, scrolled.)
            const float at = pageOffset().y_, left = -pageOffset().x_;
            const float top = viewportTop() - at, bottom = (win_h > 0 ? win_h : 1000.0f) - at, right = left + laid_out_width_;
            std::unordered_set<std::string> shown;
            for (size_t i = 0; i < layout_.images_wanted.size(); ++i) {
                std::string url = web::resolveUrl(page.base, layout_.images_wanted[i]);
                float far = 1e9f;
                if (i < layout_.images_wanted_at.size()) {
                    const auto [x, y] = layout_.images_wanted_at[i];
                    const float dx = x < left - 400 ? left - 400 - x : x > right ? x - right : 0;   // (its left edge: a little before the left is shown)
                    const float dy = y < top - 400 ? top - 400 - y : y > bottom ? y - bottom : 0;
                    far = dx + dy;
                }
                if (far == 0 && shown.size() < 512) shown.insert(url);
                if (page_->requested.count(url)) continue;
                by_distance.emplace_back(far, std::move(url));
            }
            {
                std::lock_guard<std::mutex> lock(page_->shown_mutex);
                page_->shown_images.swap(shown);
            }
            std::stable_sort(by_distance.begin(), by_distance.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        }
        // Only the nearest few at a time (and all that's shown): as each comes, the page is laid
        // out again and the next nearest asked for, from where things are by then (a carousel
        // laid out at its first slide, then moved to its 35th).
        std::vector<std::string> wanted;
        for (auto& [d, url] : by_distance) {
            if (wanted.size() >= kImagesAtOnce && d > 0) break;
            wanted.push_back(std::move(url));
        }
        if (!wanted.empty() && on_images_) on_images_(page_, std::move(wanted));
        textBaselines();
    }

    // The engine puts a run's baseline 0.8em below where it's told: answer in those
    // terms, for the baseline the font's own ascent put it on.
    void textBaselines() {
        text_y_.assign(layout_.ops.size(), 0);
        for (size_t i = 0; i < layout_.ops.size(); ++i)
            text_y_[i] = textTop(layout_.ops[i]);
    }
    float textTop(const web::PaintOp& op) {
        return op.kind == web::PaintKind::Text ? op.y + measurer_.ascent(op.font) - 0.8f * op.font.size : 0;
    }

    // The page's own ops as last laid out, with its frames' put in again (a frame's page
    // lays out nothing of its owner's).
    void spliceAgain() {
        if (unpainted_) return finishPainting();
        frames_dirty_ = false;
        ++splices_;
        if (!own_ops_) return layOutUndrawnFrames();   // (none drawn: hidden ones may be there)
        layout_.ops = *own_ops_;
        layout_.images_wanted.resize(own_images_);
        size_t frames_drawn = 0;
        frame_pins_.clear();
        layout_.ops = spliceInto(std::move(layout_.ops), page_, 0, 0, 0, frames_drawn);
        layOutUndrawnFrames();
        keepScrolled();
        ++layout_gen_;
        ++perf_.frames_only;
        std::vector<std::string> wanted;
        for (size_t i = own_images_; i < layout_.images_wanted.size() && wanted.size() < kImagesAtOnce; ++i)
            if (!page_->requested.count(layout_.images_wanted[i])) wanted.push_back(layout_.images_wanted[i]);
        if (!wanted.empty() && on_images_) on_images_(page_, std::move(wanted));
        textBaselines();
    }

    static void fill(fbx::xrender::DisplayList& dl, float x, float y, float w, float h, web::Color c, float radius = 0) {
        fbx::shared::RectData r{};
        r.x_ = x;
        r.y_ = y;
        r.width_ = w;
        r.height_ = h;
        r.r_ = static_cast<float>(c.r) / 255;
        r.g_ = static_cast<float>(c.g) / 255;
        r.b_ = static_cast<float>(c.b) / 255;
        r.a_ = static_cast<float>(c.a) / 255;
        r.border_radius_ = radius;
        dl.addCommand(fbx::shared::CommandType::DrawRect, {reinterpret_cast<const uint8_t*>(&r), sizeof(r)});
    }

    // One line's text, in the fonts it takes: usually there's only one.
    void text(fbx::xrender::DisplayList& dl, const web::PaintOp& op, float x, float y) {
        if (op.gradient && op.gw > 0 && op.gh > 0) return gradientText(dl, op, x, y);
        if (op.font.letter_spacing == 0) return plainText(dl, op, x, y);
        for (auto& [piece, at] : spacedPieces(op))
            plainText(dl, piece, x + at, y);
    }
    // Filled with a gradient (background-clip: text): letter by letter, each the gradient's
    // colour where its middle is. (Glyphs can't take a gradient whole here.)
    void gradientText(fbx::xrender::DisplayList& dl, const web::PaintOp& op, float x, float y) {
        constexpr uint32_t kW = 128, kH = 32;
        const web::Raster r = web::renderGradient(*op.gradient, op.gw, op.gh, kW, kH);
        if (r.empty() || r.rgba.size() < static_cast<size_t>(r.width) * r.height * 4) return;
        const auto sample = [&](float px, float py) {
            const auto ix = static_cast<uint32_t>(std::clamp((px - op.gx) / op.gw * static_cast<float>(r.width), 0.0f, static_cast<float>(r.width - 1)));
            const auto iy = static_cast<uint32_t>(std::clamp((py - op.gy) / op.gh * static_cast<float>(r.height), 0.0f, static_cast<float>(r.height - 1)));
            const uint8_t* q = &r.rgba[(static_cast<size_t>(iy) * r.width + ix) * 4];
            return web::Color{q[0], q[1], q[2], static_cast<uint8_t>(std::lround(q[3] * std::clamp(op.opacity, 0.0f, 1.0f)))};
        };
        web::PaintOp spaced = op;
        spaced.gradient.reset();
        const float mid_y = op.y + op.h / 2;
        if (spaced.font.letter_spacing == 0) {
            // As letters, then: spacedPieces splits only what's spaced.
            const std::vector<std::string_view> letters = web::spacedLetters(op.text);
            float at = 0;
            for (const std::string_view l : letters) {
                const float lw = measurer_.width(l, op.font);
                if (l != " ") {
                    web::PaintOp one = spaced;
                    one.text.assign(l);
                    one.color = sample(op.x + at + lw / 2, mid_y);
                    plainText(dl, one, x + at, y);
                }
                at += lw;
            }
            return;
        }
        for (auto& [piece, at] : spacedPieces(spaced)) {
            piece.color = sample(op.x + at + measurer_.width(piece.text, piece.font) / 2, mid_y);
            plainText(dl, piece, x + at, y);
        }
    }
    // With letter-spacing, letter by letter, each with how far along it is.
    std::vector<std::pair<web::PaintOp, float>> spacedPieces(const web::PaintOp& op) {
        std::vector<std::pair<web::PaintOp, float>> out;
        const std::vector<std::string_view> letters = op.font.letter_spacing != 0 ? web::spacedLetters(op.text) : std::vector<std::string_view>{};
        web::PaintOp one = op;
        one.font.letter_spacing = 0;
        if (letters.size() < 2) {
            out.emplace_back(std::move(one), 0.0f);
            return out;
        }
        // (The kerning between them, spread evenly.)
        std::vector<float> widths;
        float sum = 0;
        for (const std::string_view l : letters) sum += widths.emplace_back(measurer_.width(l, one.font));
        const float between = op.font.letter_spacing + (measurer_.width(op.text, one.font) - sum) / static_cast<float>(letters.size());
        float x = 0;
        for (size_t i = 0; i < letters.size(); ++i) {
            if (letters[i] != " ") {
                one.text.assign(letters[i]);
                out.emplace_back(one, x);
            }
            x += widths[i] + between;
        }
        return out;
    }
    void plainText(fbx::xrender::DisplayList& dl, const web::PaintOp& op, float x, float y) {
        const std::vector<web::FontRun> runs = web::fontRuns(op.text, op.font);
        for (const web::FontRun& run : runs) {
            const std::string_view piece = std::string_view(op.text).substr(run.begin, run.end - run.begin);
            textRun(dl, op, piece, run.family, x, y);
            if (runs.size() > 1) x += measurer_.width(piece, op.font);
        }
    }

    static void textRun(fbx::xrender::DisplayList& dl, const web::PaintOp& op, std::string_view piece, const std::string& family, float x, float y) {
        fbx::shared::TextData td{};
        td.x_ = x;
        td.y_ = y;
        td.font_size_ = op.font.size;
        td.r_ = static_cast<float>(op.color.r) / 255;
        td.g_ = static_cast<float>(op.color.g) / 255;
        td.b_ = static_cast<float>(op.color.b) / 255;
        td.a_ = static_cast<float>(op.color.a) / 255;
        td.string_length_ = static_cast<uint32_t>(piece.size());
        td.font_weight_ = static_cast<uint16_t>(std::clamp((op.font.weight + 50) / 100 * 100, 100, 900));
        td.font_style_ = static_cast<uint8_t>(op.font.italic ? fbx::xrender::FontStyle::Italic : fbx::xrender::FontStyle::Normal);
        const size_t n = std::min(family.size(), sizeof(td.font_family_) - 1);
        std::memcpy(td.font_family_, family.data(), n);
        td.font_family_[n] = '\0';
        std::vector<uint8_t> payload(sizeof(td) + piece.size());
        std::memcpy(payload.data(), &td, sizeof(td));
        std::memcpy(payload.data() + sizeof(td), piece.data(), piece.size());
        dl.addCommand(fbx::shared::CommandType::DrawText, payload);
    }

    // Rasters we've drawn on the CPU (SVG, gradients, tinted masks), by what they show.
    using CachedRaster = web::RasterCache::Entry;

    // How many pixels to draw something shown this big: all of them, within limits.
    static std::pair<uint32_t, uint32_t> rasterSize(float w, float h) {
        double pw = std::max(1.0, std::round(static_cast<double>(w))), ph = std::max(1.0, std::round(static_cast<double>(h)));
        const double side = static_cast<double>(web::kMaxRasterSide);
        const double fit = std::min({1.0, side / pw, side / ph, std::sqrt(static_cast<double>(web::kMaxRasterPixels) / (pw * ph))});
        return {static_cast<uint32_t>(std::max(1.0, std::floor(pw * fit))), static_cast<uint32_t>(std::max(1.0, std::floor(ph * fit)))};
    }

    const CachedRaster* cached(const std::string& key, const std::function<web::Raster()>& draw) {
        const CachedRaster* r = rasters_.find(key);
        if (!r) {
            web::Raster made = draw();   // (which may draw others)
            r = &rasters_.add(key, std::move(made), nextImageId());
        }
        return r->raster.empty() ? nullptr : r;
    }

    void drawRaster(fbx::xrender::DisplayList& dl, const CachedRaster& r, float x, float y, float w, float h, float opacity = 1) {
        if (opacity <= 0) return;
        if (group_) {
            groupRaster(r.raster, x, y, w, h, opacity);
            return;
        }
        fbx::shared::ImageData d{};
        d.x_ = x;
        d.y_ = y;
        d.width_ = w;
        d.height_ = h;
        d.texture_id_ = r.id;
        d.pixel_ptr_ = r.raster.rgba.data();
        d.pixel_width_ = r.raster.width;
        d.pixel_height_ = r.raster.height;
        d.opacity_ = opacity;
        dl.addCommand(fbx::shared::CommandType::DrawImage, {reinterpret_cast<const uint8_t*>(&d), sizeof(d)});
    }

    // A number as cache keys want it: its bytes. (std::to_string(float) goes through
    // snprintf and the locale's lock: building the keys of a page's gradients each paint was
    // most of what painting cost.)
    template <typename T>
    static std::string keyNum(T v) {
        static_assert(std::is_arithmetic_v<T>);
        return std::string(reinterpret_cast<const char*>(&v), sizeof v);
    }

    static std::string colorKey(web::Color c) {
        return keyNum((static_cast<uint32_t>(c.r) << 24) | (static_cast<uint32_t>(c.g) << 16) | (static_cast<uint32_t>(c.b) << 8) | c.a);
    }

    static std::string gradientKey(const web::Gradient& g) {
        std::string k = keyNum(static_cast<int>(g.kind)) + (g.repeating ? "r" : "") + "|" + keyNum(g.angle) + "|" +
                        keyNum(g.to_x) + "," + keyNum(g.to_y) + "|" + keyNum(g.center_x.px) + "," +
                        keyNum(g.center_x.percent) + "," + keyNum(g.center_y.px) + "," + keyNum(g.center_y.percent) +
                        "|" + (g.circle ? "c" : "e") + keyNum(static_cast<int>(g.extent)) + (g.explicit_size ? "s" : "") +
                        keyNum(g.radius_x.px) + "," + keyNum(g.radius_x.percent) + "," + keyNum(g.radius_y.px) + "," +
                        keyNum(g.radius_y.percent) + "|" + keyNum(g.from);
        for (const web::GradientStop& st : g.stops)
            k += (st.hint ? "|h" : "|") + colorKey(st.color) + (st.has_position ? "@" + keyNum(st.position.px) + "," + keyNum(st.position.percent) : "");
        return k;
    }

    // An op's cache key, kept while its layout stands (and, where its key depends on where it
    // falls on the pixel grid, for that place): made once, not every paint.
    struct OpMemo {
        float fx = NAN, fy = NAN;
        std::string key;
    };
    float view_bottom_ = kMaxWindowHeight;   // where the window ends, as of this paint
    float zoom_across_ = 0;
    float zoom_scroll_ = -1;   // after a new zoom: where the page was scrolled to, in its pixels
    std::vector<OpMemo> op_memo_;
    uint64_t op_memo_gen_ = ~0ull;
    OpMemo* memoFor(const web::PaintOp& op) {
        if (op_memo_gen_ != layout_gen_ || op_memo_.size() != layout_.ops.size()) {
            op_memo_.assign(layout_.ops.size(), {});
            op_memo_gen_ = layout_gen_;
        }
        const web::PaintOp* base = layout_.ops.data();
        if (&op < base || &op >= base + layout_.ops.size()) return nullptr;
        return &op_memo_[static_cast<size_t>(&op - base)];
    }

    void gradient(fbx::xrender::DisplayList& dl, const web::PaintOp& op, float x, float y) {
        if (!op.gradient || op.w <= 0 || op.h <= 0) return;
        const auto [pw, ph] = rasterSize(op.w, op.h);
        OpMemo* memo = memoFor(op);
        std::string fallback;
        std::string& key = memo ? memo->key : fallback;
        if (key.empty())
            key = "g:" + gradientKey(*op.gradient) + ":" + keyNum(op.w) + "x" + keyNum(op.h) +
                  (op.radius > 0 ? ":r" + keyNum(op.radius) + "," + keyNum(op.radius_y) : std::string());
        const web::Gradient& g = *op.gradient;
        const float w = op.w, h = op.h, rx = op.radius, ry = op.radius_y;
        if (const CachedRaster* r = cached(key, [&, pw = pw, ph = ph] {
                web::Raster out = web::renderGradient(g, w, h, pw, ph);
                if (rx > 0 && out.width > 0) web::roundCorners(out, rx * static_cast<float>(out.width) / w, ry * static_cast<float>(out.height) / h);
                return out;
            }))
            drawRaster(dl, *r, x, y, op.w, op.h);
    }

    static std::string boxKey(const web::BoxPaint& b) {
        std::string k = keyNum(static_cast<int>(b.part)) + (b.mixed ? "m" : b.checked ? "x" : "o");
        if (b.part == web::BoxPaint::Part::Slider) k += (b.off ? "-" : "+") + keyNum(b.at);
        if (b.part >= web::BoxPaint::Part::Checkbox && b.part <= web::BoxPaint::Part::Slider) k += colorKey(b.accent);
        for (const auto& g : b.gradients)
            if (g) k += "[" + gradientKey(*g) + "]";
        for (const auto& g : b.masks) k += "m[" + (g ? gradientKey(*g) : std::string()) + "]";
        if (!b.masks.empty()) k += keyNum(static_cast<int>(b.mask_composite));
        const auto f = [&](float v) { k += "," + keyNum(v); };
        f(b.w); f(b.h); f(b.ox); f(b.oy);
        for (const auto& r : b.radii) { f(r[0]); f(r[1]); }
        for (int i = 0; i < 4; ++i) {
            f(b.border[i]);
            k += ":" + colorKey(b.colors[i]) + ":" + keyNum(static_cast<int>(b.styles[i]));
        }
        k += "|" + colorKey(b.background);
        f(b.shadow.x); f(b.shadow.y); f(b.shadow.blur); f(b.shadow.spread);
        k += colorKey(b.shadow.color);
        return k;
    }

    void boxPaint(fbx::xrender::DisplayList& dl, const web::PaintOp& op, float x, float y) {
        if (!op.box || op.w <= 0 || op.h <= 0) return;
        // On whole pixels, its fraction moved inside it, so nothing is resampled. The
        // fraction to a quarter pixel: scrolling moves the page by any amount, and each
        // new fraction was a new picture, drawn again on the CPU (shadows blurred again)
        // every frame of a scroll.
        x = std::round(x * 4) / 4;
        y = std::round(y * 4) / 4;
        const float x0 = std::floor(x), y0 = std::floor(y);
        const auto placed = [&] {
            web::BoxPaint box = *op.box;
            box.ox += x - x0;
            box.oy += y - y0;
            return box;
        };
        const float w = std::ceil(op.w + x - x0), h = std::ceil(op.h + y - y0);
        const auto [pw, ph] = rasterSize(w, h);
        OpMemo* memo = memoFor(op);
        const float fx = x - x0, fy = y - y0;
        if (memo && (memo->key.empty() || memo->fx != fx || memo->fy != fy)) {
            memo->key = "b:" + boxKey(placed()) + ":" + keyNum(pw) + "x" + keyNum(ph);
            memo->fx = fx;
            memo->fy = fy;
        }
        std::string fallback;
        if (!memo) fallback = "b:" + boxKey(placed()) + ":" + keyNum(pw) + "x" + keyNum(ph);
        const std::string& key = memo ? memo->key : fallback;
        if (const CachedRaster* r = cached(key, [&, pw = pw, ph = ph] { return web::renderBoxPaint(placed(), w, h, pw, ph); })) drawRaster(dl, *r, x0, y0, w, h, op.opacity);
    }

    void inlineSvg(fbx::xrender::DisplayList& dl, const web::PaintOp& op, float x, float y) {
        if (!op.node || !styles_ || op.w <= 0 || op.h <= 0) return;
        const auto [pw, ph] = rasterSize(op.w, op.h);
        char ptr[32];
        std::snprintf(ptr, sizeof ptr, "%p", static_cast<const void*>(op.node));
        // What it is now, not only which element: a script changing it (a path's d, a
        // class) was drawn as it had been. One with a <use> draws what it points to,
        // anywhere in the page: drawn again whenever the page changes (donga.com's logo
        // and icons, <use>s of a sprite its scripts put in later, never came).
        uint64_t h = 1469598103934665603ull;
        const auto mix = [&h](std::string_view v) {
            for (const char c : v) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
            h = (h ^ 0xff) * 1099511628211ull;
        };
        bool uses = false;
        std::vector<const web::Node*> todo{op.node};
        while (!todo.empty()) {
            const web::Node* n = todo.back();
            todo.pop_back();
            mix(n->name);
            mix(n->data);
            for (const auto& a : n->attrs) {
                mix(a.name);
                mix(a.value);
            }
            // A picture in it (<image href>, yes24.com's logo): fetched as any image is, and
            // drawn again once it's here.
            if (n->name == "image" && n->ns == web::Namespace::Svg && page_) {
                const std::string* href = n->attr("href");
                if (!href) href = n->attr("xlink:href");
                if (href && !href->empty() && (*href)[0] != '#') {
                    const LoadedImage* img = images_.find(*href);
                    mix(img ? "here" : "coming");
                    if (!img && on_images_) {
                        std::string url = web::resolveUrl(page_->base, *href);
                        if (!page_->requested.count(url)) on_images_(page_, {std::move(url)});
                    }
                }
            }
            if (n->name == "use") {
                uses = true;
                // One pointing into another file (namu.wiki's icons: <use href="fa.svg#icon">):
                // that file fetched as an image is, and drawn again once it's here.
                const std::string* href = n->attr("href");
                if (!href) href = n->attr("xlink:href");
                if (href && !href->empty() && (*href)[0] != '#' && page_) {
                    const std::string file = href->substr(0, href->find('#'));
                    const LoadedImage* doc = images_.find(file);
                    mix(doc ? "here" : "coming");
                    if (!doc && on_images_) {
                        std::string url = web::resolveUrl(page_->base, file);
                        if (!page_->requested.count(url)) on_images_(page_, {std::move(url)});
                    }
                }
            }
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
        if (uses) h ^= change_gen_ * 0x9E3779B97F4A7C15ull;
        const std::string key = std::string("s:") + ptr + ":" + keyNum(pw) + "x" + keyNum(ph) + ":" + colorKey(op.color) + ":" + std::to_string(h);
        if (const CachedRaster* r = cached(key, [&, pw = pw, ph = ph] { return svgRaster(op, pw, ph, styles_.get()); }))
            drawRaster(dl, *r, x, y, op.w, op.h, op.opacity);
    }
    // An inline <svg> drawn at this size, styled by these styles (the page's, or a print's).
    web::Raster svgRaster(const web::PaintOp& op, uint32_t pw, uint32_t ph, const web::StyledDocument* styles) {
        const web::Node* node = op.node;
        const web::Color color = op.color;
        const web::SvgUseResolver external = [this](const std::string& href) -> const web::Node* {
            const size_t hash_at = href.find('#');
            if (hash_at == std::string::npos) return nullptr;
            const LoadedImage* doc = images_.find(href.substr(0, hash_at));
            return doc && doc->svg ? doc->svg->elementById(std::string_view(href).substr(hash_at + 1)) : nullptr;
        };
        const web::SvgImageResolver pictures = [this](const std::string& href, uint32_t w, uint32_t h) -> std::shared_ptr<const web::Raster> {
            const LoadedImage* img = images_.find(href);
            if (!img) return nullptr;
            if (img->svg) {
                // Its own shape kept, near the size it's drawn at.
                const web::SvgSize& size = img->svg->size();
                float nw = size.width.value_or(0), nh = size.height.value_or(0);
                if ((nw <= 0 || nh <= 0) && size.ratio > 0) nw = 300, nh = 300 / size.ratio;
                if (nw <= 0 || nh <= 0) nw = 300, nh = 150;
                if (w && h) {
                    const float k = std::max(static_cast<float>(w) / nw, static_cast<float>(h) / nh);
                    nw *= k;
                    nh *= k;
                }
                const auto px = [](float v) { return static_cast<uint32_t>(std::clamp(std::ceil(v), 1.0f, 4096.0f)); };
                auto r = std::make_shared<web::Raster>(img->svg->render(px(nw), px(nh), &svgTexts()));
                return r->empty() ? nullptr : r;
            }
            if (img->width == 0 || img->height == 0 || img->shownPixels().empty()) return nullptr;
            return std::make_shared<web::Raster>(web::Raster{img->width, img->height, img->shownPixels()});
        };
        const web::SvgTextResolver& texts = svgTexts();
        return web::renderSvg(*node, pw, ph, styles, color, nullptr, &external, &pictures, &texts,
                              op.w > 0 ? static_cast<float>(pw) / op.w : 1);
    }

    // A <canvas>'s pixels as its scripts left them: a new image (a new texture) each
    // time they change, the old one let go when it's no longer drawn.
    // (A frame's: from its page's scripts.)
    [[nodiscard]] web::PageScript* scriptOwning(const web::Node* n) const {
        if (!page_) return nullptr;
        if (frames_.empty()) return page_->script.get();
        const std::shared_ptr<Page> frame = frameOwning(n);
        return frame ? frame->script.get() : page_->script.get();
    }
    const LoadedImage* canvasImage(const web::Node* canvas) {
        web::PageScript* script = canvas ? scriptOwning(canvas) : nullptr;
        if (!script) return nullptr;
        uint64_t version = 0;
        const std::shared_ptr<const web::Raster> raster = script->canvasImage(canvas, version);
        if (!raster || raster->empty()) return nullptr;
        auto& [shown_version, image] = canvas_images_[canvas];
        // (Not a half-drawn one, while its script runs: as it was, till that's done.)
        if ((shown_version != version && !XApplication::breathing()) || image.width == 0) {
            shown_version = version;
            retireImageId(image.id);
            image.raster = raster;
            image.width = raster->width;
            image.height = raster->height;
            image.id = nextImageId();
        }
        return &image;
    }

    // A WebGL canvas's frame, shown from the GPU it's on.
    bool canvasOnGpu(fbx::xrender::DisplayList& dl, const web::PaintOp& op, float x, float y) {
        web::PageScript* script = scriptOwning(op.node);
        const auto frame = script ? script->canvasOnGpu(op.node) : std::nullopt;
        if (!frame) return false;
        auto& on_gpu = static_cast<CanvasOnGpu&>(*frame->image);
        fbx::xkit::SharedImage& shared = *on_gpu.shared;
        if (on_gpu.shown != frame->version || !shared.id) {
            on_gpu.shown = frame->version;
            shared.id = nextImageId();
            shared.premultiplied = frame->premultiplied;
        }
        fbx::shared::ImageData d{};
        d.x_ = x;
        d.y_ = y;
        d.width_ = op.w;
        d.height_ = op.h;
        d.texture_id_ = shared.id;
        d.pixel_width_ = shared.width;
        d.pixel_height_ = shared.height;
        d.uv_x0_ = op.u0;
        d.uv_y0_ = op.v0;
        d.uv_x1_ = op.u1;
        d.uv_y1_ = op.v1;
        d.opacity_ = static_cast<float>(op.color.a) / 255;
        if (d.opacity_ > 0) dl.addCommand(fbx::shared::CommandType::DrawImage, {reinterpret_cast<const uint8_t*>(&d), sizeof(d)});
        return true;
    }

    // The part of a picture's pixels an op shows (object-fit: cover crops).
    static web::Raster croppedTo(web::Raster in, const web::PaintOp& op) {
        if (op.u0 <= 0 && op.v0 <= 0 && op.u1 >= 1 && op.v1 >= 1) return in;
        const auto px = [](float f, uint32_t n) { return std::min<uint32_t>(n, static_cast<uint32_t>(std::max(0.0f, std::round(f * static_cast<float>(n))))); };
        const uint32_t x0 = px(op.u0, in.width), x1 = std::max(x0 + 1, px(op.u1, in.width));
        const uint32_t y0 = px(op.v0, in.height), y1 = std::max(y0 + 1, px(op.v1, in.height));
        if (x1 > in.width || y1 > in.height) return in;
        web::Raster out;
        out.width = x1 - x0;
        out.height = y1 - y0;
        out.rgba.resize(static_cast<size_t>(out.width) * out.height * 4);
        for (uint32_t row = 0; row < out.height; ++row)
            std::memcpy(&out.rgba[static_cast<size_t>(row) * out.width * 4], &in.rgba[(static_cast<size_t>(y0 + row) * in.width + x0) * 4],
                        static_cast<size_t>(out.width) * 4);
        return out;
    }

    void image(fbx::xrender::DisplayList& dl, const web::PaintOp& op, float x, float y) {
        const bool on_canvas = op.text == web::kCanvasSource;
        if (on_canvas && !op.tint && op.radius <= 0 && !group_ && !(op.filter && !op.filter->empty()) && op.node && canvasOnGpu(dl, op, x, y)) return;
        const LoadedImage* loaded = on_canvas ? canvasImage(op.node) : images_.find(op.text);
        if (!loaded) return;
        const float opacity = op.tint ? 1.0f : static_cast<float>(op.color.a) / 255;   // (a tint's is in what's drawn)
        if (opacity <= 0) return;
        const bool cropped = op.u0 > 0 || op.v0 > 0 || op.u1 < 1 || op.v1 < 1;
        const bool filtered = op.filter && !op.filter->empty();
        // Pixel art enlarged: each of its pixels a square, made here at the size shown.
        const bool squares = op.pixelated && !loaded->svg && op.w > static_cast<float>(loaded->width) * (op.u1 - op.u0) * 1.01f;
        if (loaded->svg || op.tint || op.radius > 0 || filtered || squares || (cropped && group_)) {
            // Drawn for this size (an SVG), or only its alpha in a colour (a mask).
            // An SVG, or rounded corners, at the size shown; a mask at the image's own.
            // Rounded corners alone, on a picture no smaller than it's shown or a video's
            // frame (a new one each time: resampled, it cost ~20 ms a frame), at its own
            // size too: its corners are cut there and the GPU scales it.
            const bool own_size = !loaded->svg && !filtered && !squares && op.radius > 0 &&
                                  ((op.node && op.node->isHtml("video")) ||
                                   (static_cast<float>(loaded->width) * (op.u1 - op.u0) >= op.w && static_cast<float>(loaded->height) * (op.v1 - op.v0) >= op.h));
            const auto [pw, ph] = !own_size && (loaded->svg || op.radius > 0 || filtered || squares) ? rasterSize(op.w, op.h)
                                                                                         : std::pair<uint32_t, uint32_t>{loaded->width, loaded->height};
            char ptr[32];
            std::snprintf(ptr, sizeof ptr, "%p#%u", static_cast<const void*>(loaded), loaded->id);
            std::string filter_key;
            if (filtered)
                for (const web::Filter& f : *op.filter) filter_key += ":f" + keyNum(static_cast<int>(f.kind)) + "=" + keyNum(f.amount);
            const std::string crop_key = filter_key + (cropped ? ":c" + keyNum(op.u0) + "," + keyNum(op.v0) + "," + keyNum(op.u1) + "," + keyNum(op.v1) : std::string());
            const std::string key = std::string("i:") + ptr + ":" + keyNum(pw) + "x" + keyNum(ph) + crop_key + (op.tint ? ":" + colorKey(op.color) : "") +
                                    (op.radius > 0 ? ":r" + keyNum(op.radius) + "," + keyNum(op.radius_y) + "@" + keyNum(op.w) + "x" + keyNum(op.h) : "") + (squares ? ":sq" : "");
            const bool tint = op.tint;
            const float rx = op.radius, ry = op.radius_y, shown_w = op.w, shown_h = op.h;
            const web::Color color = op.color;
            const CachedRaster* r = cached(key, [&, pw = pw, ph = ph] {
                web::Raster out;
                if (loaded->svg) {
                    if (cropped) {
                        // The whole picture at the size it's drawn at, then the part shown.
                        const float sw = std::max(1.0f, static_cast<float>(pw) / std::max(0.001f, op.u1 - op.u0));
                        const float sh = std::max(1.0f, static_cast<float>(ph) / std::max(0.001f, op.v1 - op.v0));
                        out = croppedTo(loaded->svg->render(static_cast<uint32_t>(std::min(8192.0f, sw)), static_cast<uint32_t>(std::min(8192.0f, sh)), &svgTexts()), op);
                        if (out.width != pw || out.height != ph) out = web::resampled(out, pw, ph);
                    } else {
                        out = loaded->svg->render(pw, ph, &svgTexts());
                    }
                } else {
                    out.width = loaded->width;
                    out.height = loaded->height;
                    out.rgba = loaded->shownPixels();
                    out = croppedTo(std::move(out), op);
                    if (!own_size && (out.width != pw || out.height != ph)) out = squares ? web::enlargedSquares(out, pw, ph) : web::resampled(out, pw, ph);
                }
                if (filtered && shown_w > 0) web::applyFilters(out, *op.filter, static_cast<float>(out.width) / shown_w);
                if (rx > 0 && shown_w > 0 && shown_h > 0)
                    web::roundCorners(out, rx * static_cast<float>(out.width) / shown_w, ry * static_cast<float>(out.height) / shown_h);
                if (tint)
                    for (size_t i = 0; i + 3 < out.rgba.size(); i += 4) {
                        out.rgba[i] = color.r;
                        out.rgba[i + 1] = color.g;
                        out.rgba[i + 2] = color.b;
                        out.rgba[i + 3] = static_cast<uint8_t>(out.rgba[i + 3] * color.a / 255);
                    }
                return out;
            });
            if (r) drawRaster(dl, *r, x, y, op.w, op.h, opacity);
            return;
        }
        if (group_) {
            web::Raster r;
            r.width = loaded->width;
            r.height = loaded->height;
            r.rgba = loaded->shownPixels();
            groupRaster(r, x, y, op.w, op.h, opacity);
            return;
        }
        fbx::shared::ImageData d{};
        d.x_ = x;
        d.y_ = y;
        d.width_ = op.w;
        d.height_ = op.h;
        d.texture_id_ = loaded->id;
        d.pixel_ptr_ = loaded->shownPixels().data();
        d.pixel_width_ = loaded->width;
        d.pixel_height_ = loaded->height;
        d.uv_x0_ = op.u0;
        d.uv_y0_ = op.v0;
        d.uv_x1_ = op.u1;
        d.uv_y1_ = op.v1;
        d.opacity_ = opacity;
        dl.addCommand(fbx::shared::CommandType::DrawImage, {reinterpret_cast<const uint8_t*>(&d), sizeof(d)});
    }

    // ── Transforms ──
    // The compositor draws rectangles, text and images upright. What a rotation, scale or
    // skew holds, when it's no text, is drawn here on the CPU through the matrix, once,
    // and handed over as one image; with text in it, it's drawn untransformed.

    // Into the group being drawn: a raster shown at (x, y, w, h) on screen.
    void groupRaster(const web::Raster& r, float x, float y, float w, float h, float opacity = 1) {
        if (r.empty()) return;
        const web::Matrix place = web::Matrix::translate(x, y).after(web::Matrix::scaling(w / static_cast<float>(r.width), h / static_cast<float>(r.height)));
        group_->drawRaster(r, group_m_.after(place), opacity);
    }

    // The TransformEnd that closes the TransformBegin at `begin` (the list's end if none).
    [[nodiscard]] size_t transformEnd(size_t begin) const {
        int depth = 0;
        for (size_t k = begin; k < layout_.ops.size(); ++k) {
            if (layout_.ops[k].kind == web::PaintKind::TransformBegin) ++depth;
            else if (layout_.ops[k].kind == web::PaintKind::TransformEnd && --depth == 0) return k;
        }
        return layout_.ops.size();
    }

    // Each drawing op from `begin` to `end` with the matrix in force (page coordinates).
    template <typename F>
    void eachTransformed(size_t begin, size_t end, F&& f) const {
        std::vector<web::Matrix> stack;
        std::vector<bool> shaped;   // (which of those on the stack are cut to a clip-path shape)
        group_clips_.clear();
        group_shapes_.clear();
        for (size_t k = begin; k < end && k < layout_.ops.size(); ++k) {
            const web::PaintOp& op = layout_.ops[k];
            if (op.kind == web::PaintKind::ClipBegin) group_clips_.emplace_back(&op, stack.empty() ? web::Matrix{} : stack.back());
            else if (op.kind == web::PaintKind::ClipEnd) { if (!group_clips_.empty()) group_clips_.pop_back(); }
            if (op.kind == web::PaintKind::TransformBegin) {
                stack.push_back(stack.empty() ? op.transform : stack.back().after(op.transform));
                // A group inside with a clip-path shape of its own: what's in it is cut to it
                // too (the group's own is cut where it's drawn: see drawTransformed).
                shaped.push_back(k != begin && op.clip_shape);
                if (shaped.back()) group_shapes_.emplace_back(&op, stack.back());
            } else if (op.kind == web::PaintKind::TransformEnd) {
                if (!stack.empty()) stack.pop_back();
                if (!shaped.empty()) {
                    if (shaped.back() && !group_shapes_.empty()) group_shapes_.pop_back();
                    shaped.pop_back();
                }
            }
            else if (op.kind != web::PaintKind::ClipBegin && op.kind != web::PaintKind::ClipEnd && !stack.empty()) f(op, stack.back());
        }
    }

    // What the group from `begin` to `end` draws, as a hash: every op's kind, place, colour,
    // transform and content (an image: its source and whether it's here yet).
    std::string groupKey(size_t begin, size_t end) {
        uint64_t h = 1469598103934665603ull;
        const auto mix = [&](const void* p, size_t n) {
            const auto* b = static_cast<const unsigned char*>(p);
            for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
        };
        const auto str = [&](const std::string& v) { mix(v.data(), v.size()); mix("\0", 1); };
        for (size_t k = begin; k < end && k < layout_.ops.size(); ++k) {
            const web::PaintOp& op = layout_.ops[k];
            mix(&op.kind, sizeof op.kind);
            const float geom[] = {op.x, op.y, op.w, op.h, op.radius, op.radius_y, op.u0, op.v0, op.u1, op.v1};
            mix(geom, sizeof geom);
            mix(&op.color, sizeof op.color);
            switch (op.kind) {
                case web::PaintKind::TransformBegin:
                    mix(&op.transform, sizeof op.transform);
                    mix(&op.blur, sizeof op.blur);
                    if (op.shadows)
                        for (const web::Filter& f : *op.shadows) {
                            const float v[] = {f.amount, f.dx, f.dy};
                            mix(v, sizeof v);
                            mix(&f.color, sizeof f.color);
                        }
                    break;
                case web::PaintKind::Image: {
                    str(op.text);
                    const bool here = images_.find(op.text) != nullptr;
                    mix(&here, sizeof here);
                    mix(&op.pixelated, sizeof op.pixelated);
                    // A <canvas>: what its scripts have drawn so far (a map's tiles drawn into
                    // a scaled canvas stayed the empty first picture of it).
                    if (web::PageScript* script = op.text == web::kCanvasSource && op.node ? scriptOwning(op.node) : nullptr) {
                        uint64_t version = 0;
                        (void)script->canvasImage(op.node, version);
                        mix(&version, sizeof version);
                    }
                    if (op.filter)
                        for (const web::Filter& f : *op.filter) {   // (field by field: no padding bytes)
                            mix(&f.kind, sizeof f.kind);
                            mix(&f.amount, sizeof f.amount);
                        }
                    break;
                }
                case web::PaintKind::Gradient: if (op.gradient) str(gradientKey(*op.gradient)); break;
                case web::PaintKind::Box: if (op.box) str(boxKey(*op.box)); mix(&op.opacity, sizeof op.opacity); break;
                case web::PaintKind::Svg: mix(&op.node, sizeof op.node); mix(&op.opacity, sizeof op.opacity); break;
                case web::PaintKind::Text:
                    if (op.gradient) {
                        str(gradientKey(*op.gradient));
                        mix(&op.gx, sizeof op.gx);
                        mix(&op.gy, sizeof op.gy);
                        mix(&op.gw, sizeof op.gw);
                        mix(&op.gh, sizeof op.gh);
                        mix(&op.opacity, sizeof op.opacity);
                    }
                    str(op.font.family);
                    mix(&op.font.size, sizeof op.font.size);
                    mix(&op.font.letter_spacing, sizeof op.font.letter_spacing);
                    mix(&op.font.weight, sizeof op.font.weight);
                    mix(&op.font.italic, sizeof op.font.italic);
                    str(op.text);
                    break;
                default: str(op.text); break;
            }
        }
        char buf[24];
        std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
        return buf;
    }

    // The group drawn into a canvas, each op through to_canvas after its own transform
    // (or, `unscaled`, without it).
    web::Raster renderGroup(size_t begin, size_t end, const web::Matrix& to_canvas, int pw, int ph, Offset at, bool unscaled,
                                            fbx::xrender::DisplayList& dl) {
        web::Canvas canvas(pw, ph);
        group_ = &canvas;
        // Rounded clips (overflow hidden with border-radius, inside the group): what's in
        // them drawn into a layer of its own, then onto the group through their shapes'
        // coverage, as the box around a clip can only cut a rectangle. One layer for a
        // run of ops in the same rounded clips.
        std::unique_ptr<web::Canvas> layer, mask;
        std::vector<const web::PaintOp*> layer_clips;
        const auto flush = [&] {
            if (layer) {
                canvas.resetClip();
                canvas.composite(*layer, 1, mask.get());
            }
            layer.reset();
            mask.reset();
            layer_clips.clear();
            group_ = &canvas;
        };
        eachTransformed(begin, end, [&](const web::PaintOp& op, const web::Matrix& m) {
            const web::Matrix page_to_canvas = unscaled ? to_canvas : to_canvas.after(m);
            std::vector<const web::PaintOp*> rounded;
            for (const auto& [c, cm] : group_clips_)
                if (c->radius > 0) rounded.push_back(c);
            for (const auto& [g, gm] : group_shapes_) rounded.push_back(g);
            if (rounded != layer_clips) {
                flush();
                if (!rounded.empty()) {
                    std::vector<float> alpha(static_cast<size_t>(pw) * static_cast<size_t>(ph), 1.0f);
                    const auto cut = [&](const web::Contours& shape, bool even_odd) {
                        const web::Canvas cover = web::Canvas::coverage(static_cast<uint32_t>(pw), static_cast<uint32_t>(ph), shape, even_odd);
                        const std::vector<float>& px = cover.pixels();
                        for (size_t k = 0; k < alpha.size(); ++k) alpha[k] *= px[k * 4 + 3];
                    };
                    for (const auto& [c, cm] : group_clips_) {
                        if (c->radius <= 0) continue;
                        const web::Matrix to = unscaled ? to_canvas : to_canvas.after(cm);
                        cut(web::transformed(web::roundedRect(c->x, c->y, c->w, c->h, c->radius, c->radius), to), false);
                    }
                    for (const auto& [g, gm] : group_shapes_) {
                        const web::Matrix to = unscaled ? to_canvas : to_canvas.after(gm);
                        cut(web::transformed(*g->clip_shape, to), g->clip_even_odd);
                    }
                    mask = std::make_unique<web::Canvas>(web::Canvas::fromAlpha(static_cast<uint32_t>(pw), static_cast<uint32_t>(ph), alpha));
                    layer = std::make_unique<web::Canvas>(static_cast<uint32_t>(pw), static_cast<uint32_t>(ph));
                    layer_clips = std::move(rounded);
                    group_ = layer.get();
                }
            }
            web::Canvas& target = *group_;
            // The clips inside the group (a turned one by the box around it).
            target.resetClip();
            if (!group_clips_.empty()) {
                float l = 0, t = 0, r = static_cast<float>(pw), b = static_cast<float>(ph);
                for (const auto& [c, cm] : group_clips_) {
                    const web::Matrix to = unscaled ? to_canvas : to_canvas.after(cm);
                    const web::Point q[4] = {to.apply({c->x, c->y}), to.apply({c->x + c->w, c->y}), to.apply({c->x, c->y + c->h}), to.apply({c->x + c->w, c->y + c->h})};
                    l = std::max(l, std::min({q[0].x, q[1].x, q[2].x, q[3].x}));
                    t = std::max(t, std::min({q[0].y, q[1].y, q[2].y, q[3].y}));
                    r = std::min(r, std::max({q[0].x, q[1].x, q[2].x, q[3].x}));
                    b = std::min(b, std::max({q[0].y, q[1].y, q[2].y, q[3].y}));
                }
                if (!(r > l && b > t)) return;
                target.setClip(l, t, r - l, b - t);
            }
            if (op.kind == web::PaintKind::Text) {
                groupText(op, page_to_canvas);
                return;
            }
            if (op.kind == web::PaintKind::Rect) {
                target.fill(web::transformed(web::roundedRect(op.x, op.y, op.w, op.h, op.radius, op.radius), page_to_canvas), false, web::Paint{op.color, nullptr, 1});
                return;
            }
            // The helpers place things on screen: back to the page, then through.
            group_m_ = page_to_canvas.after(web::Matrix::translate(-at.x_, -at.y_));
            const float x = op.x + at.x_, oy = op.y + at.y_;
            switch (op.kind) {
                case web::PaintKind::Image: image(dl, op, x, oy); break;
                case web::PaintKind::Gradient: gradient(dl, op, x, oy); break;
                case web::PaintKind::Svg: inlineSvg(dl, op, x, oy); break;
                case web::PaintKind::Box: boxPaint(dl, op, x, oy); break;
                default: break;
            }
        });
        flush();
        group_ = nullptr;
        return canvas.toRaster();
    }

    // backdrop-filter: what the page has drawn so far behind the box at ops[index], blurred
    // (or coloured) in its place (pytorch.org's notice, GitHub's and Apple's frosted bars).
    // Only what reaches into the box is drawn, and small where it'll be blurred anyway; kept
    // until that changes, so it costs nothing while the page stands still.
    void backdrop(fbx::xrender::DisplayList& dl, size_t index, Offset at, Offset page_at) {
        const web::PaintOp box = layout_.ops[index];
        if (!box.filter) return;
        // The part of it in the window, in whole pixels of the page as it's scrolled.
        const float left = box.x + (at.x_ - page_at.x_), top = box.y + (at.y_ - page_at.y_);
        const float l = std::max(left, -page_at.x_), r = std::min(left + box.w, -page_at.x_ + pageWidth());
        const float t = std::max(top, std::floor(-page_at.y_)), b = std::min(top + box.h, std::ceil(-page_at.y_ + view_bottom_));
        const float w = r - l, h = b - t;
        if (!(w >= 1) || !(h >= 1)) return;
        float blur = 0;
        for (const web::Filter& f : *box.filter)
            if (f.kind == web::Filter::Kind::Blur) blur = std::sqrt(blur * blur + f.amount * f.amount);
        const auto [full_w, full_h] = rasterSize(w, h);
        const float small = blur > 0 ? std::clamp(3 / blur, 0.125f, 1.0f) : 1.0f;   // (a blur of 3 pixels there)
        const auto size = [&](uint32_t full) { return std::max(1, static_cast<int>(std::ceil(static_cast<float>(full) * small))); };
        const int pw = size(full_w), ph = size(full_h);

        // What's behind it, placed from the part's corner, as one group.
        std::vector<web::PaintOp> behind(2);
        behind[0].kind = web::PaintKind::TransformBegin;
        behind[1].kind = web::PaintKind::Rect;
        behind[1].w = w;
        behind[1].h = h;
        behind[1].color = layout_.canvas;
        std::vector<web::Matrix> stack;
        std::vector<web::Shift> pinned;
        web::Shift by;
        for (size_t k = 0; k < index; ++k) {
            const web::PaintOp& op = layout_.ops[k];
            using K = web::PaintKind;
            if (op.kind == K::PinBegin || op.kind == K::PinEnd) {
                if (op.kind == K::PinBegin)
                    pinned.push_back(pinShift(op.pin));
                else if (!pinned.empty())
                    pinned.pop_back();
                by = pinned.empty() ? web::Shift{} : pinned.back();
                continue;
            }
            if (op.kind == K::Backdrop) continue;
            if (op.kind == K::ClipEnd || op.kind == K::TransformEnd) {
                if (op.kind == K::TransformEnd && !stack.empty()) stack.pop_back();
                // (With nothing in it: not there.)
                if (behind.size() > 2 && behind.back().kind == (op.kind == K::ClipEnd ? K::ClipBegin : K::TransformBegin)) behind.pop_back();
                else behind.push_back(op);
                continue;
            }
            const web::Shift of = op.kind == K::ClipBegin && op.pin != web::PaintOp::kPinHere ? pinShift(op.pin) : by;
            const float mx = of.x - l, my = of.y - t;
            if (op.kind == K::TransformBegin) {
                stack.push_back(stack.empty() ? op.transform : stack.back().after(op.transform));
            } else if (op.kind != K::ClipBegin) {
                const web::Matrix m = stack.empty() ? web::Matrix{} : stack.back();
                float x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
                for (const web::Point p : {web::Point{op.x, op.y}, web::Point{op.x + op.w, op.y}, web::Point{op.x, op.y + op.h}, web::Point{op.x + op.w, op.y + op.h}}) {
                    const web::Point q = m.apply(p);
                    x0 = std::min(x0, q.x + mx);
                    x1 = std::max(x1, q.x + mx);
                    y0 = std::min(y0, q.y + my);
                    y1 = std::max(y1, q.y + my);
                }
                if (!(x1 > 0 && x0 < w && y1 > 0 && y0 < h)) continue;
            }
            web::PaintOp moved = op;
            moved.x += mx;
            moved.y += my;
            moved.gx += mx;
            moved.gy += my;
            if (op.kind == K::TransformBegin) {
                moved.transform = web::Matrix::translate(mx, my).after(op.transform).after(web::Matrix::translate(-mx, -my));
                if (op.clip_shape) moved.clip_shape = std::make_shared<const web::Contours>(web::transformed(*op.clip_shape, web::Matrix::translate(mx, my)));
            }
            behind.push_back(std::move(moved));
        }
        web::PaintOp end;
        end.kind = web::PaintKind::TransformEnd;
        behind.push_back(std::move(end));

        layout_.ops.swap(behind);
        struct Back {   // (the page's own again, whatever happens)
            std::vector<web::PaintOp>&a, &b;
            ~Back() { a.swap(b); }
        } back{layout_.ops, behind};
        const size_t count = layout_.ops.size();
        std::string key = "b:" + groupKey(0, count) + ":" + keyNum(static_cast<float>(full_w)) + "x" + keyNum(static_cast<float>(full_h));
        for (const web::Filter& f : *box.filter) key += ":f" + keyNum(static_cast<int>(f.kind)) + "=" + keyNum(f.amount);
        if (box.clip_shape)
            for (const auto& contour : *box.clip_shape)
                for (const web::Point p : contour) key += keyNum(p.x) + "," + keyNum(p.y) + ";";
        key += ":" + keyNum(l - left) + "," + keyNum(t - top);
        const CachedRaster* drawn = cached(key, [&, full_w = full_w, full_h = full_h] {
            web::Raster out = renderGroup(0, count, web::Matrix::scaling(static_cast<float>(pw) / w, static_cast<float>(ph) / h), pw, ph, Offset{0, 0}, false, dl);
            if (out.empty()) return out;
            web::applyFilters(out, *box.filter, static_cast<float>(pw) / w);
            // Solid to its edges: the page is there all over, and the blur fades a picture's
            // edges into the nothing around it.
            if (std::none_of(box.filter->begin(), box.filter->end(), [](const web::Filter& f) { return f.kind == web::Filter::Kind::Opacity; }))
                for (size_t i = 3; i < out.rgba.size(); i += 4) out.rgba[i] = 255;
            if (!box.clip_shape) return out;   // (stretched as it's drawn)
            out = web::resampled(out, full_w, full_h);
            const web::Matrix m = web::Matrix::scaling(static_cast<float>(full_w) / w, static_cast<float>(full_h) / h).after(web::Matrix::translate(left - l, top - t));
            const web::Canvas mask = web::Canvas::coverage(full_w, full_h, web::transformed(*box.clip_shape, m), false);
            const std::vector<float>& cover = mask.pixels();
            for (size_t i = 0, n = static_cast<size_t>(out.width) * out.height; i < n; ++i)
                out.rgba[i * 4 + 3] = static_cast<uint8_t>(std::lround(out.rgba[i * 4 + 3] * std::clamp(cover[i * 4 + 3], 0.0f, 1.0f)));
            return out;
        });
        if (drawn) drawRaster(dl, *drawn, l + page_at.x_, t + page_at.y_, w, h, box.opacity);
    }

    // A group only scaled (no rotation or skew), all of it alike: drawn once as it is
    // untransformed and stretched to where the scale puts it. A scale that animates
    // (a banner growing in as the page comes) had the whole group drawn again on the
    // CPU every frame; now it's the same picture each frame. False if it isn't one.
    bool drawScaled(fbx::xrender::DisplayList& dl, size_t begin, size_t end, Offset at) {
        bool first = true, ok = true;
        web::Matrix m0;
        float l = INFINITY, t = INFINITY, r = -INFINITY, b = -INFINITY;
        eachTransformed(begin, end, [&](const web::PaintOp& op, const web::Matrix& m) {
            if (first) {
                m0 = m;
                first = false;
            } else if (m.a != m0.a || m.b != m0.b || m.c != m0.c || m.d != m0.d || m.e != m0.e || m.f != m0.f) {
                ok = false;
            }
            l = std::min(l, op.x);
            t = std::min(t, op.y);
            r = std::max(r, op.x + op.w);
            b = std::max(b, op.y + op.h);
        });
        if (first || !ok || m0.b != 0 || m0.c != 0 || !(m0.a > 0) || !(m0.d > 0)) return false;
        if (!(r > l && b > t) || !std::isfinite(l) || !std::isfinite(t) || !std::isfinite(r) || !std::isfinite(b)) return true;
        // Only what can be seen of it (and a margin), in its own coordinates: a carousel's
        // list of a hundred slides is 70000 px wide, and squeezed into one raster its
        // slides came out blank (11st.co.kr's banner). Rounded out to 512 px, so a list
        // moving a little is drawn again only now and then.
        {
            const float vl = (-at.x_ - kOffscreenMargin - m0.e) / m0.a, vr = (-at.x_ + pageWidth() + kOffscreenMargin - m0.e) / m0.a;
            const float vt = (-at.y_ - kOffscreenMargin - m0.f) / m0.d, vb = (-at.y_ + kMaxWindowHeight + kOffscreenMargin - m0.f) / m0.d;
            const auto down = [](float v) { return std::floor(v / 512) * 512; };
            const auto up = [](float v) { return std::ceil(v / 512) * 512; };
            l = std::max(l, down(vl));
            r = std::min(r, up(vr));
            t = std::max(t, down(vt));
            b = std::min(b, up(vb));
            if (!(r > l && b > t)) return true;
        }
        l = std::floor(l);
        t = std::floor(t);
        r = std::ceil(r);
        b = std::ceil(b);
        const web::Point p0 = m0.apply({l, t}), p1 = m0.apply({r, b});
        const float y = p0.y + at.y_;
        if (y > view_bottom_ + kOffscreenMargin || p1.y + at.y_ < -kOffscreenMargin) return true;
        const auto [pw, ph] = rasterSize(r - l, b - t);
        // Its content without the outermost transform: the same whatever the scale.
        const std::string key = "s:" + groupKey(begin + 1, end) + ":" + keyNum(l) + "," + keyNum(t) + ":" + keyNum(pw) + "x" + keyNum(ph);
        const web::Matrix to_canvas = web::Matrix::scaling(static_cast<float>(pw) / (r - l), static_cast<float>(ph) / (b - t)).after(web::Matrix::translate(-l, -t));
        const CachedRaster* drawn = cached(key, [&, pw = pw, ph = ph] { return renderGroup(begin, end, to_canvas, pw, ph, at, true, dl); });
        if (drawn) drawRaster(dl, *drawn, p0.x + at.x_, y, p1.x - p0.x, p1.y - p0.y);
        return true;
    }

    // One line's text into the group's canvas: its glyphs at the size they come out, then
    // through the matrix. (Unshaped: see shapes.)
    void groupText(const web::PaintOp& whole, const web::Matrix& m) {
        for (auto& [piece, at] : spacedPieces(whole)) {
            web::PaintOp one = std::move(piece);
            one.x += at;
            groupPiece(one, m);
        }
    }
    void groupPiece(const web::PaintOp& op, const web::Matrix& m) {
        if (op.text.empty() || op.color.a == 0) return;
        const float k = std::clamp(m.scale(), 0.05f, 16.0f);
        const float baseline = op.y + measurer_.ascent(op.font);
        float x = op.x;
        for (const web::FontRun& run : web::fontRuns(op.text, op.font)) {
            const std::string piece = op.text.substr(run.begin, run.end - run.begin);
            const float w = measurer_.width(piece, op.font);
            std::string font = op.font.italic ? "italic " : "";
            font += std::to_string(std::clamp((op.font.weight + 50) / 100 * 100, 100, 900)) + " " + std::to_string(op.font.size) + "px " +
                    (run.family.empty() ? std::string("sans-serif") : "\"" + run.family + "\"");
            const auto drawn = canvasText(piece, font, k, true);
            if (drawn && !drawn->mask.empty() && drawn->advance > 0) {
                const float asc = std::round(drawn->ascent * k) / k;
                // (As wide as layout has it: hinting rounds each glyph's advance.)
                const web::Matrix place = web::Matrix::translate(x, baseline - asc).after(web::Matrix::scaling(w / drawn->advance / k, 1 / k));
                const web::Color solid{op.color.r, op.color.g, op.color.b, 255};
                group_->drawRaster(drawn->mask, m.after(place), static_cast<float>(op.color.a) / 255, &solid);
            }
            x += w;
        }
    }

    // Scripts whose letters join or reorder, which takes shaping.
    static bool shapes(const std::string& utf8) {
        for (size_t i = 0; i + 1 < utf8.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(utf8[i]), d = static_cast<unsigned char>(utf8[i + 1]);
            if (c >= 0xD6 && c <= 0xDF) return true;                     // Hebrew, Arabic, Syriac, ...
            if (c == 0xE0) return true;                                  // Indic scripts, Thai, Lao
            if (c == 0xE1 && d >= 0x80 && d <= 0x83) return true;        // Myanmar
            if (c == 0xE1 && d >= 0x9E && d <= 0x9F) return true;        // Khmer
            if (c == 0xEF && (d >= 0xAC && d != 0xBC && d != 0xBD && d != 0xBF && d != 0xBE)) return true;   // Arabic forms
        }
        return false;
    }

    // Draws the group from `begin` to `end`; false if it's left to be drawn untransformed.
    // `round`: the clip it's in, if that has rounded corners (the engine's clips are
    // rectangles): a group that covers it is drawn cut to it, its corners rounded.
    // A clip shape, as a cache key: its points and rule.
    static std::string shapeKey(const web::PaintOp& op) {
        std::string k = op.clip_even_odd ? "e" : "n";
        for (const auto& contour : *op.clip_shape)
            for (const web::Point p : contour) k += keyNum(p.x) + "," + keyNum(p.y) + ";";
        return k;
    }

    // The group's picture kept by its mask gradients' alpha (added, as mask-composite's
    // default), each over the group's box; outside the box, nothing.
    static void applyGradientMask(web::Raster& out, const web::PaintOp& op, const web::Matrix& to_canvas) {
        const web::Matrix m = to_canvas.after(op.transform);
        const web::Point p0 = m.apply(web::Point{op.x, op.y}), p1 = m.apply(web::Point{op.x + op.w, op.y + op.h});
        const float bx0 = std::min(p0.x, p1.x), by0 = std::min(p0.y, p1.y), bx1 = std::max(p0.x, p1.x), by1 = std::max(p0.y, p1.y);
        const uint32_t gw = static_cast<uint32_t>(std::clamp(std::lround(bx1 - bx0), 1L, 8192L));
        const uint32_t gh = static_cast<uint32_t>(std::clamp(std::lround(by1 - by0), 1L, 8192L));
        std::vector<float> keep(static_cast<size_t>(gw) * gh, 0.0f);
        for (const auto& g : *op.masks) {
            if (!g) continue;
            const web::Raster r = web::renderGradient(*g, op.w, op.h, gw, gh);
            if (r.width != gw || r.height != gh) continue;
            for (size_t i = 0; i < keep.size(); ++i) {
                const float a = r.rgba[i * 4 + 3] / 255.0f;
                keep[i] = keep[i] + a * (1 - keep[i]);
            }
        }
        for (uint32_t y = 0; y < out.height; ++y)
            for (uint32_t x = 0; x < out.width; ++x) {
                const float fx = (static_cast<float>(x) + 0.5f - bx0) * static_cast<float>(gw) / std::max(bx1 - bx0, 1e-3f);
                const float fy = (static_cast<float>(y) + 0.5f - by0) * static_cast<float>(gh) / std::max(by1 - by0, 1e-3f);
                float k = 0;
                if (fx >= 0 && fy >= 0 && fx < static_cast<float>(gw) && fy < static_cast<float>(gh))
                    k = keep[static_cast<size_t>(fy) * gw + static_cast<size_t>(fx)];
                uint8_t& a = out.rgba[(static_cast<size_t>(y) * out.width + x) * 4 + 3];
                a = static_cast<uint8_t>(std::lround(a * k));
            }
    }

    bool drawTransformed(fbx::xrender::DisplayList& dl, size_t begin, size_t end, Offset at, const web::PaintOp* round = nullptr) {
        // filter: blur(): always drawn as one picture (text too), with room for the blur.
        const float blur = begin < layout_.ops.size() ? layout_.ops[begin].blur : 0;
        // filter: drop-shadow(): the same, with room for the shadows.
        const std::vector<web::Filter>* shadows = begin < layout_.ops.size() ? layout_.ops[begin].shadows.get() : nullptr;
        float reach = blur * 3;
        if (shadows)
            for (const web::Filter& f : *shadows) reach = std::max(reach, std::max(std::abs(f.dx), std::abs(f.dy)) + f.amount * 3 + 1);
        const bool spread = blur > 0 || shadows;
        // clip-path: polygon() and the like: always drawn as one picture, cut to the shape.
        const web::PaintOp* shaped = begin < layout_.ops.size() && layout_.ops[begin].clip_shape ? &layout_.ops[begin] : nullptr;
        // mask-image gradients: drawn as one picture too, kept by their alpha.
        const web::PaintOp* masked = begin < layout_.ops.size() && layout_.ops[begin].masks && !layout_.ops[begin].masks->empty() ? &layout_.ops[begin] : nullptr;
        bool text = false, plain = true, unshaped = false;
        float l = INFINITY, t = INFINITY, r = -INFINITY, b = -INFINITY;
        eachTransformed(begin, end, [&](const web::PaintOp& op, const web::Matrix& m) {
            if (op.kind == web::PaintKind::Text) {
                text = true;
                // Scarcely scaled (a hover's, the end of a growing-in): as it is, and crisp.
                if (std::abs(m.a - 1) > 0.02f || std::abs(m.d - 1) > 0.02f || std::abs(m.b) > 0.005f || std::abs(m.c) > 0.005f) plain = false;
                if (shapes(op.text)) unshaped = true;
            }
            for (const web::Point p : {web::Point{op.x, op.y}, web::Point{op.x + op.w, op.y}, web::Point{op.x, op.y + op.h}, web::Point{op.x + op.w, op.y + op.h}}) {
                const web::Point q = m.apply(p);
                l = std::min(l, q.x);
                t = std::min(t, q.y);
                r = std::max(r, q.x);
                b = std::max(b, q.y);
            }
        });
        // Squeezed to nothing (scale(0): how skip links and closed menus hide until
        // focused): nothing to see, text or not. A group with text was drawn untransformed,
        // so it showed in full (ikea.com's "Skip to main content").
        if (!(r - l >= 0.5f) || !(b - t >= 0.5f)) {
            bool any = false;
            eachTransformed(begin, end, [&](const web::PaintOp&, const web::Matrix&) { any = true; });
            if (any) return true;
        }
        if (spread) {
            l -= reach;
            t -= reach;
            r += reach;
            b += reach;
        }
        // Covering a rounded clip (toss.im's hero video, scaled down into its round-cornered
        // box): drawn as one picture of the clip's area, its corners rounded like the box's.
        constexpr float kSlack = 0.5f;
        const bool rounded = round && !text && !spread && !masked && l <= round->x + kSlack && t <= round->y + kSlack && r >= round->x + round->w - kSlack &&
                             b >= round->y + round->h - kSlack && round->w > 0 && round->h > 0;
        if (rounded) {
            l = round->x;
            t = round->y;
            r = round->x + round->w;
            b = round->y + round->h;
        }
        if (text && (plain || unshaped) && !spread && !shaped && !masked) return false;
        if (!text && !rounded && !spread && !shaped && !masked && drawScaled(dl, begin, end, at)) return true;
        if (!(r > l && b > t) || !std::isfinite(l) || !std::isfinite(t) || !std::isfinite(r) || !std::isfinite(b)) return true;
        if (text) {
            // Only what can be seen, in steps of 512 px: sharp text of a whole page turned
            // or scaled is more than a raster may hold.
            const auto down = [](float v) { return std::floor(v / 512) * 512; };
            const auto up = [](float v) { return std::ceil(v / 512) * 512; };
            l = std::max(l, down(-at.x_));
            r = std::min(r, up(-at.x_ + pageWidth()));
            t = std::max(t, down(-at.y_ - kOffscreenMargin));
            b = std::min(b, up(-at.y_ + kMaxWindowHeight));
            if (!(r > l && b > t)) return true;
        }
        l = std::floor(l);
        t = std::floor(t);
        r = std::ceil(r);
        b = std::ceil(b);
        const float y = t + at.y_;
        if (y > view_bottom_ + kOffscreenMargin || y + (b - t) < -kOffscreenMargin) return true;
        const auto [pw, ph] = rasterSize(r - l, b - t);
        // Keyed by what the group holds, not by the layout it came in: a page that lays
        // itself out again and again (a ticker, a carousel) used to have every group drawn
        // anew on the CPU for each layout, which was most of what the browser spent.
        const float rx = rounded ? round->radius : 0, ry = rounded ? (round->radius_y > 0 ? round->radius_y : round->radius) : 0;
        const std::string key = "t:" + groupKey(begin, end) + ":" + keyNum(l) + "," + keyNum(t) + ":" + keyNum(pw) + "x" + keyNum(ph) +
                                (rounded ? ":r" + keyNum(rx) + "," + keyNum(ry) : std::string()) + (shaped ? ":s" + shapeKey(*shaped) : std::string()) +
                                (masked ? ":m" + keyNum(static_cast<float>(reinterpret_cast<uintptr_t>(masked->masks.get()) & 0xffffff)) + "," + keyNum(masked->x) + "," + keyNum(masked->y) + "," + keyNum(masked->w) + "," + keyNum(masked->h) : std::string());
        const web::Matrix to_canvas = web::Matrix::scaling(static_cast<float>(pw) / (r - l), static_cast<float>(ph) / (b - t)).after(web::Matrix::translate(-l, -t));
        const float shown_w = r - l, shown_h = b - t;
        const CachedRaster* drawn = cached(key, [&, pw = pw, ph = ph] {
            web::Raster out = renderGroup(begin, end, to_canvas, pw, ph, at, false, dl);
            if (blur > 0 && out.width > 0 && shown_w > 0)
                web::applyFilters(out, {web::Filter{web::Filter::Kind::Blur, blur}}, static_cast<float>(out.width) / shown_w);
            if (shadows && out.width > 0 && shown_w > 0) web::applyFilters(out, *shadows, static_cast<float>(out.width) / shown_w);
            if (rx > 0 && out.width > 0 && out.height > 0)
                web::roundCorners(out, rx * static_cast<float>(out.width) / shown_w, ry * static_cast<float>(out.height) / shown_h);
            if (shaped && out.width > 0 && out.height > 0) {
                // The shape through the group's own transform, onto this picture; what's
                // outside it is let go.
                const web::Matrix m = to_canvas.after(shaped->transform);
                web::Contours mapped = *shaped->clip_shape;
                for (auto& contour : mapped)
                    for (web::Point& p : contour) p = m.apply(p);
                const web::Canvas mask = web::Canvas::coverage(out.width, out.height, mapped, shaped->clip_even_odd);
                const std::vector<float>& cover = mask.pixels();
                for (size_t i = 0, n = static_cast<size_t>(out.width) * out.height; i < n; ++i)
                    out.rgba[i * 4 + 3] = static_cast<uint8_t>(std::lround(out.rgba[i * 4 + 3] * std::clamp(cover[i * 4 + 3], 0.0f, 1.0f)));
            }
            if (masked && out.width > 0 && out.height > 0) applyGradientMask(out, *masked, to_canvas);
            return out;
        });
        if (drawn) drawRaster(dl, *drawn, l + at.x_, t + at.y_, r - l, b - t);
        return true;
    }

    bool fonts_recheck_ = false;     // a script changed a sheet: its fonts looked at again
    web::Canvas* group_ = nullptr;   // a transformed group being drawn into
    mutable std::vector<std::pair<const web::PaintOp*, web::Matrix>> group_clips_;   // around the op eachTransformed is at
    mutable std::vector<std::pair<const web::PaintOp*, web::Matrix>> group_shapes_;  // the clip-path groups it's in (not the outermost)
    web::Matrix group_m_;            // screen coordinates to its canvas
    uint64_t layout_gen_ = 0;
    // boxOf's: where each element's box is among the layout's, and of which that was.
    mutable std::unordered_map<const web::Node*, size_t> box_at_;
    mutable uint64_t box_at_gen_ = 0;
    mutable const web::ElementBox* box_at_of_ = nullptr;
    mutable size_t box_at_size_ = 0;
    // Find on the page: what's looked for (folded), each match's pieces in their runs (in the
    // order of the ops), which match is current, and the layout they were found in.
    struct SelPiece { size_t op; float x, w; };
    std::optional<TextSpot> sel_anchor_, sel_focus_;
    std::vector<SelPiece> sel_pieces_;
    const web::Node* sel_frame_ = nullptr;   // the frame it's in (its <iframe>; null: the page)
    std::weak_ptr<Page> keys_in_;
    mutable std::vector<const web::Node*> op_frames_;   // frameOfOp's, of this layout
    mutable uint64_t op_frames_gen_ = ~uint64_t{0};
    uint64_t sel_gen_ = 0;
    struct SelRun { std::string text; float x = 0, y = 0; };
    struct SelPlace { const web::Node* node = nullptr; size_t at = 0; };
    std::array<SelPlace, 2> sel_places_;     // in an editable box: the same, by where in its text
    const web::Node* sel_host_ = nullptr;    // the editable box it's in, and stays in (null: none; only ever compared)
    bool sel_away_ = false, sel_forward_ = true, sel_caret_ = false;   // its text isn't shown just now: selected when it is
    bool sel_empty_ = false;                 // that has no text: the caret's at its start
    std::string composing_;                  // what an input method is putting together there (setComposing)
    float caret_x_ = -1;                     // how far along Up and Down go (below 0: where the caret is)
    std::array<SelRun, 2> sel_runs_;   // the first and last runs selected, to know them again
    struct FindPiece {
        size_t op = 0;
        float x = 0, w = 0;
        size_t match = 0;
        int pin = -1;
    };
    std::string find_query_;
    std::vector<FindPiece> find_pieces_;
    size_t find_count_ = 0, find_current_ = 0, find_ops_ = 0;
    uint64_t find_gen_ = ~uint64_t{0};
    bool find_scroll_ = false;

    std::shared_ptr<Page> page_;
    std::unordered_map<const web::Node*, std::pair<uint64_t, LoadedImage>> canvas_images_;
    std::function<void(const std::shared_ptr<Page>&, std::vector<web::WebFontFace>)> on_fonts_;
    std::function<void(const std::shared_ptr<Page>&, std::vector<std::string>)> on_images_;
    std::function<void(const std::shared_ptr<Page>&, std::vector<std::string>)> on_sheets_;
    std::function<void(const std::shared_ptr<Page>&, const web::Node*, std::string)> on_frame_;
    struct Frame {
        // Its page as last laid out, and what from: laid out again only when one of those changes.
        struct LaidFor {
            const Page* page = nullptr;
            uint64_t changes = 0, fonts = 0;
            float w = 0, h = 0;
            size_t sheets = 0, images = 0, failed = 0;
            bool operator==(const LaidFor&) const = default;
        };
        LaidFor laid_for;
        std::optional<web::PageLayout> laid;
        std::string src;                 // its src, resolved
        std::string url;                 // what was asked for (src, or where a link took it)
        std::shared_ptr<Page> page;      // once it's here
        float w = 0, h = 0;              // its area, as last laid out
        bool drawn = false;              // (w, h are its: loaded undrawn, its scripts were told undrawn_w x h)
        float undrawn_w = 300, undrawn_h = 150;   // laid out at, while it isn't drawn (an <iframe>'s own size)
        uint64_t drawn_in = 0;           // the splice it was last drawn in
        float x = 0, y = 0;              // (on the page)
        int pin = -1;                    // what it moves with there (pinAt); its boxes' and links' are such too
        int base = -1;                   // what its page does: that too, or its own if there's more of it than shows
        std::vector<web::ElementBox> boxes;   // its page's, in the frame's own coordinates
        std::vector<web::LinkArea> links;
        struct TextRun { const web::Node* node; web::ElementRect at; int pin; };
        std::vector<TextRun> texts;      // its runs of text
        std::shared_ptr<const web::StyledDocument> styles;   // what it was laid out with
    };
    const Frame* frameFor(const Page* p) const {
        for (const auto& [iframe, f] : frames_)
            if (f.page.get() == p) return &f;
        return nullptr;
    }
    std::map<const web::Node*, Frame> frames_;
    uint64_t splices_ = 0;   // (spliceFrames, counted)

    // A frame is asked for once it's drawn (spliceInto); one that isn't (hidden, out of the
    // page's area, display:none) is loaded all the same, as every browser does: the page's
    // scripts talk to it (reCAPTCHA's picture challenge is a frame hidden till it's needed;
    // its checkbox waited for it for ever). Not loading="lazy" ones: those wait to be seen.
    // Its scripts are given 300x150 (an <iframe>'s own size) till it's drawn.
    void loadUndrawnFrames() {
        if (!on_frame_) return;
        std::vector<std::pair<std::shared_ptr<Page>, int>> owners{{page_, 0}};
        for (const auto& [iframe, f] : frames_)
            if (f.page && f.page->doc && !f.page->live_in) owners.emplace_back(f.page, 1);
        for (const auto& [owner, depth] : owners) {
            if (!owner || !owner->doc || depth >= 3) continue;
            std::vector<const web::Node*> todo{owner->doc->root()};
            for (size_t seen = 0; !todo.empty() && seen < 200000; ++seen) {
                const web::Node* n = todo.back();
                todo.pop_back();
                todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
                if (!n->isHtml("iframe") || frames_.count(n)) continue;
                const std::string* src = n->attr("src");
                const std::string* loading = n->attr("loading");
                if (!src || src->empty() || n->attr("srcdoc") || (loading && *loading == "lazy")) continue;
                const std::string url = web::resolveUrl(owner->base, *src);
                if (!(url.starts_with("http://") || url.starts_with("https://") || (url.starts_with("file:") && owner->url.starts_with("file:"))))
                    continue;
                if (frames_.size() >= 32) return;
                Frame& f = frames_[n];
                const auto size = [n](const char* a, float d) {
                    const std::string* v = n->attr(a);
                    const float x = v ? std::strtof(v->c_str(), nullptr) : 0;
                    return x >= 1 && x <= 4096 ? x : d;
                };
                f.undrawn_w = size("width", 300);
                f.undrawn_h = size("height", 150);
                f.src = url;   // (as spliceInto keys it: drawn later, it's the same one)
                f.url = url;
                on_frame_(owner, n, url);
            }
        }
    }

    // A frame's page laid out at w x h (as it was, if nothing it's laid out from has changed).
    web::PageLayout layOutFrame(Frame& f, const std::shared_ptr<Page>& child_page, float w, float h, uint64_t live_changes) {
        Page& child = *child_page;
        std::vector<std::string> missing_sheets;
        const auto loader = [&child, &missing_sheets](const std::string& href) {
            std::string url = web::resolveUrl(child.base, href);
            const auto it = child.sheets.find(url);
            if (it != child.sheets.end()) return it->second;
            // (A live one's come as they're put in it; another's were fetched with it.)
            if (child.live_in && child.sheets_requested.insert(url).second) missing_sheets.push_back(std::move(url));
            return std::string{};
        };
        // (Unchanged since it was laid out, and nothing it's laid out from either: as it was.)
        const Frame::LaidFor laid_for{&child, child.changes + (child.live_in ? live_changes : 0), fonts_epoch_, w, h, child.sheets.size(),
                                      page_ ? page_->images.size() : 0, page_ ? page_->failed_images.size() : 0};
        static const bool keep_frames = std::getenv("XWEB_NO_FRAME_KEEP") == nullptr;
        web::PageLayout inner;
        if (keep_frames && f.laid && f.laid_for == laid_for && f.styles) {
            inner = *f.laid;
        } else {
            auto styles = std::make_shared<web::StyledDocument>(*child.doc, web::css::MediaContext{w, h}, loader,
                                                                [this](const web::ComputedStyle& st) { return web::chWidth(measurer_, st); }, &child.forms,
                                                                f.styles && f.laid_for.page == &child ? f.styles.get() : nullptr);
            sayFileWords();
            inner = web::layoutPage(*child.doc, *styles, measurer_, &images_, w, h, &child.forms);
            inner.reach = web::reachAcross(inner, *child.doc, *styles);
            f.styles = styles;
            f.laid = inner;
            f.laid_for = laid_for;
            if (!missing_sheets.empty() && on_sheets_) on_sheets_(child_page, std::move(missing_sheets));
        }
        return inner;
    }
    // Frames on the page not drawn this time (hidden, out of its area): laid out all the
    // same, at their size, for their scripts to measure (as every browser does: reCAPTCHA
    // sized its challenge's words from the hidden frame's, NaN here, so 0px).
    void layOutUndrawnFrames() {
        for (auto& [iframe, f] : frames_) {
            if (f.drawn_in == splices_ || !f.page || !f.page->doc || f.page->live_in) continue;
            const float w = f.w > 0 ? f.w : f.undrawn_w, h = f.w > 0 ? f.h : f.undrawn_h;
            web::PageLayout inner = layOutFrame(f, f.page, w, h, 0);
            f.pin = f.base = -1;   // (not drawn, nothing in it moves)
            for (web::ElementBox& b : inner.boxes) b.pin = -1;
            for (web::LinkArea& l : inner.links) l.pin = -1;
            f.texts.clear();
            for (const web::PaintOp& k : inner.ops)
                if (k.kind == web::PaintKind::Text && k.node && f.texts.size() < 20000) f.texts.push_back({k.node, web::ElementRect{k.x, k.y, k.w, k.h}, -1});
            f.boxes = std::move(inner.boxes);
            f.links = std::move(inner.links);
        }
    }

    // Each <iframe>'s area: its page laid out at that size and drawn there, clipped to it
    // (a frame's own scripts don't run: static frames show, a logo banner, a widget's
    // markup). A frame not asked for yet is asked for.
    void spliceFrames() {
        frames_dirty_ = false;
        own_ops_.reset();
        if (!page_ || !page_->doc) return;
        static const bool off = std::getenv("XWEB_NO_FRAMES") != nullptr;   // for telling what a frame did
        if (off) return;
        ++splices_;
        frame_pins_.clear();
        loadUndrawnFrames();
        bool any = false;
        for (const web::PaintOp& op : layout_.ops)
            if (op.kind == web::PaintKind::Image && op.text == web::kFrameSource) { any = true; break; }
        if (!any) {
            layOutUndrawnFrames();
            return;
        }
        static const bool resplice = std::getenv("XWEB_NO_FRAME_SPLICE") == nullptr;
        if (resplice) {
            own_ops_ = layout_.ops;
            own_images_ = layout_.images_wanted.size();
        } else {
            layout_.log = 0;   // (not to be taken from, with its frames' in)
        }
        size_t frames_drawn = 0;
        frame_pins_.clear();
        layout_.ops = spliceInto(std::move(layout_.ops), page_, 0, 0, 0, frames_drawn);
        layOutUndrawnFrames();
        keepScrolled();
    }
    // Ops with each frame's page's put in where its <iframe> is (`owner`: whose ops they
    // are; dx, dy: where its frame is on the page; depth: frames it's in).
    std::vector<web::PaintOp> spliceInto(std::vector<web::PaintOp> ops, const std::shared_ptr<Page>& owner, float ox, float oy, int depth, size_t& frames_drawn, int owner_pin = -1) {
        std::vector<web::PaintOp> out;
        out.reserve(ops.size());
        if (depth == 0) own_at_.assign(ops.size(), ~size_t{0});
        std::vector<int> moved_by;   // the pins it's in there
        for (web::PaintOp& op : ops) {
            if (op.kind == web::PaintKind::PinBegin) moved_by.push_back(op.pin);
            else if (op.kind == web::PaintKind::PinEnd && !moved_by.empty()) moved_by.pop_back();
            if (!(op.kind == web::PaintKind::Image && op.text == web::kFrameSource && op.node)) {
                if (depth == 0) own_at_[static_cast<size_t>(&op - ops.data())] = out.size();
                out.push_back(std::move(op));
                continue;
            }
            if (depth >= 3) continue;
            const std::string* src = op.node->attr("src");
            // (srcdoc, if it has one, before src: its page is that text. Told apart by the
            // text, so a new one is a new page.)
            const std::string* srcdoc = op.node->attr("srcdoc");
            // Nothing loaded in it, but a document of the page's scripts' making: that itself.
            uint64_t live_changes = 0;
            web::Node* live = !srcdoc && (!src || src->empty() || *src == "about:blank") && owner->script ? owner->script->frameDocument(op.node, &live_changes) : nullptr;
            if (live) {
                Frame& f = frames_[op.node];
                // (Unless a link in it has been followed elsewhere since.)
                if (f.src != kLive || (f.page && f.page->live_in && f.page->doc->root() != live)) {
                    f.src = kLive;
                    f.url = "about:blank";
                    f.page = frames_.size() <= 32 ? std::make_shared<Page>(owner, live) : nullptr;
                }
            } else {
            const std::string url = srcdoc ? std::string(kSrcdoc) : src && !src->empty() ? web::resolveUrl(owner->base, *src) : std::string{};
            if (url.empty() ||
                !(srcdoc || url.starts_with("http://") || url.starts_with("https://") || (url.starts_with("file:") && owner->url.starts_with("file:"))))
                continue;
            const std::string key = srcdoc ? url + "#" + std::to_string(std::hash<std::string>{}(*srcdoc)) : url;
            Frame& f = frames_[op.node];
            if (f.src != key) {
                f.src = key;
                f.url = url;
                f.page.reset();
                if (on_frame_ && frames_.size() <= 32) on_frame_(owner, op.node, url);
                continue;
            }
            }
            Frame& f = frames_[op.node];
            // (Its first drawing, if it was loaded undrawn: its scripts were told 300x150.)
            const float was_w = f.drawn || f.w > 0 ? f.w : f.undrawn_w, was_h = f.drawn || f.w > 0 ? f.h : f.undrawn_h;
            const bool resized = f.page && f.page->script && !f.page->live_in && (std::abs(was_w - op.w) > 0.5f || std::abs(was_h - op.h) > 0.5f);
            f.w = op.w;
            f.h = op.h;
            f.drawn = true;
            f.drawn_in = splices_;
            if (resized) {
                // (Not from inside a layout: its handlers may change the page.)
                std::weak_ptr<Page> weak = f.page;
                XApplication::post([this, weak, w = op.w, h = op.h] {
                    std::shared_ptr<Page> child = weak.lock();
                    if (!child || !child->script || !frameOf(child.get())) return;
                    child->script->resized(w, h);
                    if (dirtied(child)) frameChanged();
                });
            }
            if (!f.page || !f.page->doc || ++frames_drawn > 16) continue;
            std::shared_ptr<Page> child_page = f.page;
            Page& child = *child_page;
            web::PageLayout inner = layOutFrame(f, child_page, op.w, op.h, live_changes);
            // What in it moves by itself, numbered as the page's is; the rest moves with its page,
            // which scrolls in the frame if it's longer (what's fixed in it doesn't).
            f.pin = f.base = moved_by.empty() ? owner_pin : moved_by.back();
            const web::Node* const root = child.doc->documentElement();
            const bool longer = root && (inner.height > op.h + 1 || inner.reach > op.w + 1);   // (or wider)
            if (longer) {
                web::Pin all;
                all.scroller = root;
                all.parent = f.pin;
                all.x = ox + op.x, all.y = oy + op.y;
                all.w = op.w;
                all.h = op.h;
                all.content_w = inner.reach > op.w + 1 ? inner.reach : op.w;
                all.content_h = inner.height > op.h + 1 ? inner.height : op.h;
                // By the user, unless it's not to be: scrolling=no, or its page hides it that way.
                const std::string* said = op.node->attr("scrolling");
                const bool may = !(said && (strcasecmp(said->c_str(), "no") == 0 || strcasecmp(said->c_str(), "off") == 0));
                const web::ComputedStyle* const st = f.styles ? f.styles->styleOf(root) : nullptr;
                const web::Node* const body = child.doc->body();
                const web::ComputedStyle* const sb = f.styles && body ? f.styles->styleOf(body) : nullptr;
                all.down = may && !(st && st->hides_y) && !(sb && sb->hides_y);
                all.across = may && !(st && st->hides_x) && !(sb && sb->hides_x);
                f.base = kFramePins + static_cast<int>(frame_pins_.size());
                frame_pins_.push_back(all);
            }
            std::vector<int> as(inner.pins.size(), f.base);
            std::vector<char> in_box(inner.pins.size(), 0);
            for (size_t i = 0; i < inner.pins.size(); ++i) {
                web::Pin pin = inner.pins[i];
                const bool within = pin.parent >= 0 && static_cast<size_t>(pin.parent) < i;
                const size_t up = within ? static_cast<size_t>(pin.parent) : 0;
                in_box[i] = !pin.fixed && (pin.scroller || (within ? in_box[up] : longer));
                if (!in_box[i]) {
                    as[i] = pin.fixed ? f.pin : within ? as[up] : f.base;
                    continue;
                }
                pin.parent = within ? as[up] : f.base;
                pin.x += ox + op.x;
                pin.y += oy + op.y;
                as[i] = kFramePins + static_cast<int>(frame_pins_.size());
                frame_pins_.push_back(pin);
            }
            const auto pinned = [&](int pin) { return pin >= 0 && static_cast<size_t>(pin) < as.size() ? as[static_cast<size_t>(pin)] : f.base; };
            for (web::ElementBox& b : inner.boxes) b.pin = pinned(b.pin);
            for (web::LinkArea& l : inner.links) l.pin = pinned(l.pin);
            f.texts.clear();
            std::vector<int> in;
            for (web::PaintOp& k : inner.ops) {
                if (k.kind == web::PaintKind::PinBegin) in.push_back(k.pin = pinned(k.pin));
                else if (k.kind == web::PaintKind::PinEnd && !in.empty()) in.pop_back();
                else if (k.kind == web::PaintKind::ClipBegin) k.pin = pinned(k.pin);
                else if (k.kind == web::PaintKind::Text && k.node && f.texts.size() < 20000)
                    f.texts.push_back({k.node, web::ElementRect{k.x, k.y, k.w, k.h}, in.empty() ? f.base : in.back()});
            }
            for (const std::string& want : inner.images_wanted) layout_.images_wanted.push_back(web::resolveUrl(child.base, want));
            // (Where it is on the page: its frame's place in its owner, and its owner's.)
            const float dx = ox + op.x, dy = oy + op.y;
            f.x = dx;
            f.y = dy;
            f.boxes = std::move(inner.boxes);
            f.links = std::move(inner.links);
            const bool canvas_given = inner.canvas_given;
            const web::Color canvas = inner.canvas;
            // Its own frames first, in its coordinates (then all of it moved together).
            std::vector<web::PaintOp> inner_ops = spliceInto(std::move(inner.ops), child_page, dx, dy, depth + 1, frames_drawn, f.base);
            web::PaintOp clip;
            clip.kind = web::PaintKind::ClipBegin;
            clip.node = op.node;   // (whose, for frameOfOp)
            clip.x = op.x;   // (in its owner's coordinates, as its ops are)
            clip.y = op.y;
            clip.w = op.w;
            clip.h = op.h;
            out.push_back(clip);
            if (canvas_given) {
                // Its page's background: the canvas, which no op paints.
                web::PaintOp bg;
                bg.kind = web::PaintKind::Rect;
                bg.x = clip.x;
                bg.y = clip.y;
                bg.w = op.w;
                bg.h = op.h;
                bg.color = canvas;
                out.push_back(bg);
            }
            if (longer) {
                web::PaintOp moves;
                moves.kind = web::PaintKind::PinBegin;
                moves.pin = f.base;
                out.push_back(std::move(moves));
            }
            for (web::PaintOp& k : inner_ops) {
                k.x += op.x;
                k.y += op.y;
                if (k.kind == web::PaintKind::TransformBegin)
                    k.transform = web::Matrix::translate(op.x, op.y).after(k.transform.after(web::Matrix::translate(-op.x, -op.y)));
                out.push_back(std::move(k));
            }
            if (longer) out.emplace_back().kind = web::PaintKind::PinEnd;
            web::PaintOp end;
            end.kind = web::PaintKind::ClipEnd;
            end.node = op.node;
            out.push_back(end);
        }
        return out;
    }
    std::unique_ptr<web::StyledDocument> styles_;   // the last layout's, which inline SVG is drawn with
    // Styles made for a script since that layout (getComputedStyle), and what they found
    // missing; used by the next layout if nothing's changed (change_gen_) since.
    std::unique_ptr<web::StyledDocument> restyled_;
    // The page changed since restyled_ (or styles_) and only a chain of it was styled for
    // a script (chain_styles_): a question about anything else styles or lays it out.
    bool stale_ = false;
    std::unique_ptr<web::StyledDocument> chain_styles_;
    std::unordered_map<const web::Node*, std::shared_ptr<const std::unordered_map<std::string, std::string>>> computed_cache_;
    std::map<std::pair<const web::Node*, std::string>, std::optional<std::string>> computed_values_;

    std::vector<std::string> restyled_missing_;
    uint64_t change_gen_ = 0, restyled_gen_ = 0;
    float restyled_w_ = 0, restyled_h_ = 0;
    uint32_t fonts_epoch_ = 0;   // web fonts come (MediaContext::fonts)
    bool content_as_laid_out_ = false;   // nothing but style attributes since the layout
    bool styles_other_ = true;   // something besides what the page's script tells of, since the styles were made
    web::LayoutState layout_state_;
    web::css::ContainerSizes container_sizes_;
    int container_rounds_ = 0;
    web::Animator animator_;
    bool animate_only_ = false;          // all that's changed since is where what's moving has got to
    bool paint_only_ = false;            // and that only changes how things are painted
    double animated_at_ = 0;
    std::chrono::steady_clock::time_point drawn_at_{};
    double last_layout_ms_ = 0;          // the last whole layout, styling and all
    bool canvas_drawn_ = false;
    bool states_only_ = false;           // all that's changed since is what's hovered or pressed
    float laid_out_for_w_ = 0, laid_out_for_h_ = 0;
    bool styles_unbroken_ = false;       // each restyle since the last layout kept every style
    uint64_t laid_out_print_ = 0, laid_out_full_print_ = 0;   // contentPrint() at the last layout
    bool prints_taken_ = false;                   // (they are)
    unsigned prints_vain_ = 0, prints_skipped_ = 0;   // scripts' questions in a row that found them otherwise; layouts without
    web::LayoutChanges layout_changes_;           // since the last layoutPage (all: not known)
    uint64_t laid_out_rest_print_ = 0;            // restPrints() then
    std::vector<const web::Node*> laid_out_moving_;   // what moved then
    size_t hidden_checked_ = 0;
    bool frames_dirty_ = false;                          // a frame's page changed since
    std::optional<std::vector<web::PaintOp>> own_ops_;   // the page's ops before its frames' went in
    size_t own_images_ = 0;                              // and how many images it wanted
    std::vector<size_t> own_at_;                         // where each of own_ops_ is in layout_.ops (~0: a frame's place)
    bool shown_changed_ = true;   // since the last layout, a change taken that could show   // of the script's changes, those onlyHiddenChanged() has looked at
    bool fonts_changed_ = false;   // fonts have come since the layout
    bool page_changed_ = false;    // the styles are another page's
    uint64_t fresh_gen_ = UINT64_MAX;   // the change a script's forced layout was made after
    uint64_t asked_gen_ = 0;            // the change a script's questions (or a layout) last took in
    web::RasterCache rasters_{kMaxRasterCachePixels};
    uint64_t swept_pixels_ = 0;   // what sweepRasters() let go, till it had them all
    const web::Node* popup_ = nullptr;   // a <select> whose list is open
    Page* popup_page_ = nullptr;         // whose it is
    int popup_highlight_ = -1, popup_first_ = 0;
    bool dirty_paint_ = false;
    PageImages images_;
    web::XrenderTextMeasurer measurer_;
    web::PageLayout layout_;
    std::vector<float> text_y_;
    float laid_out_width_ = -1, laid_out_height_ = -1;
    bool dirty_ = true;
};

// ── The browser ───────────────────────────────────────────────────────────────

class Browser {
    friend class WebPageElement;   // a click on a summary

public:
    explicit Browser(std::shared_ptr<RenderWebPage> node) : node_(std::move(node)) {
        node_->onFontsWanted([this](const std::shared_ptr<Page>& page, std::vector<web::WebFontFace> faces) { loadFonts(page, std::move(faces)); });
        node_->onImagesWanted([this](const std::shared_ptr<Page>& page, std::vector<std::string> urls) {
            // Now, not at the next turn of the loop: painting what's just been laid out
            // comes first there, and a page's first whole one can take most of a second.
            loadImages(page, std::move(urls), generation_.load());
        });
        node_->onFrameWanted([this](const std::shared_ptr<Page>& page, const web::Node* iframe, std::string url) {
            // (A form posted in it: sent with its body.)
            std::optional<web::FormSubmission> post;
            if (const auto it = frame_posts_.find(iframe); it != frame_posts_.end()) {
                if (it->second.url == url) post = it->second;
                frame_posts_.erase(it);
            }
            const uint64_t mine = generation_.load();
            // <iframe srcdoc>: its page is that text, with the page's base URL.
            std::optional<std::string> srcdoc;
            if (url == kSrcdoc)
                if (const std::string* s = iframe->attr("srcdoc")) srcdoc = *s;
            // <iframe sandbox> without allow-scripts: its scripts don't run.
            bool scripted = true;
            if (const std::string* sb = iframe->attr("sandbox")) scripted = (" " + *sb + " ").find(" allow-scripts ") != std::string::npos;
            fbx::aside([this, page, iframe, url = std::move(url), mine, scripted, post = std::move(post), srcdoc = std::move(srcdoc)] {
                Resource got;
                if (srcdoc) {
                    got.ok = true;
                    got.http_status = 200;
                    got.body = *srcdoc;
                    got.content_type = "text/html; charset=utf-8";
                    got.final_url = url;
                } else {
                    got = post ? loadPost(*post, web::sameSite(page->url, url)) : load(url, web::sameSite(page->url, url), referrerFor(page->url, url));
                }
                if (!got.ok || got.http_status >= 400 || generation_.load() != mine) return;
                if (!got.content_type.empty() && got.content_type.find("html") == std::string::npos) return;
                auto child = std::make_shared<Page>();
                child->url = got.final_url.empty() ? url : got.final_url;
                child->doc = web::parseHtml(htmlFor(got, child->url), web::ParseOptions{.scripting = scripted && !std::getenv("XWEB_NO_FRAME_SCRIPTS")});
                child->base = findBase(*child->doc, srcdoc ? page->base : child->url);
                // Its pictures by absolute URL: they're looked up as the outer page's are.
                std::vector<web::Node*> todo{child->doc->root()};
                while (!todo.empty()) {
                    web::Node* n = todo.back();
                    todo.pop_back();
                    if (n->isHtml("img") || n->isHtml("source"))
                        for (web::Attribute& a : n->attrs) {
                            if (a.name == "src") a.value = web::resolveUrl(child->base, a.value);
                            else if (a.name == "srcset") {
                                std::string out;
                                std::vector<std::string> parts;
                                for (size_t at = 0, comma; at <= a.value.size(); at = comma + 1) {
                                    comma = a.value.find(',', at);
                                    if (comma == std::string::npos) comma = a.value.size();
                                    parts.push_back(a.value.substr(at, comma - at));
                                }
                                for (const std::string& part : parts) {
                                    std::string p = part;
                                    const size_t b = p.find_first_not_of(" \t\n");
                                    if (b == std::string::npos) continue;
                                    p = p.substr(b);
                                    const size_t sp = p.find_first_of(" \t\n");
                                    const std::string u = sp == std::string::npos ? p : p.substr(0, sp);
                                    if (!out.empty()) out += ", ";
                                    out += web::resolveUrl(child->base, u) + (sp == std::string::npos ? "" : p.substr(sp));
                                }
                                a.value = out;
                            }
                        }
                    todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
                }
                loadSheets(*child, generation_, mine);
                if (scripted) loadScripts(*child, generation_, mine);
                // XWEB_DEBUG_FRAMES=1: each frame's page as it comes.
                if (std::getenv("XWEB_DEBUG_FRAMES"))
                    std::fprintf(stderr, "[frame] %s: %zu scripts%s\n", child->url.c_str(), child->scripts.size(), scripted ? "" : " (sandboxed: not run)");
                XApplication::post([this, page, iframe, child, mine, scripted, url] {
                    if (generation_.load() != mine || (node_->page() != page.get() && !node_->frameOf(page.get()))) return;
                    if (node_->frameUrl(iframe) != url) return;   // (gone on to another since)
                    node_->setFrame(iframe, child);
                    content_wanted_ = true;
                    if (scripted && !std::getenv("XWEB_NO_FRAME_SCRIPTS")) {
                        startScripts(child, iframe);
                        frame_scripts_running_.push_back(child);
                    }
                });
            });
        });
        node_->onSheetsWanted([this](const std::shared_ptr<Page>& page, std::vector<std::string> urls) {
            const uint64_t mine = generation_.load();
            fbx::aside([this, page, urls = std::move(urls), mine] {
                // Each, with what it imports, then all of them into the page at once.
                std::vector<std::pair<std::string, std::string>> got_sheets;
                std::deque<std::string> queue(urls.begin(), urls.end());
                std::set<std::string> seen;
                while (!queue.empty() && got_sheets.size() < kMaxSheets && generation_.load() == mine) {
                    std::string url = std::move(queue.front());
                    queue.pop_front();
                    if (!seen.insert(url).second) continue;
                    Resource got = load(url, web::sameSite(page->url, url), referrerFor(page->url, url));
                    const bool ok = sheetUsable(got, page->url, page->doc && page->doc->quirks);
                    std::string css = ok ? web::decodeToUtf8(got.body, got.content_type) : std::string{};
                    for (const std::string& ref : web::css::parseStylesheet(css).imports) queue.push_back(web::resolveUrl(url, ref));
                    got_sheets.emplace_back(std::move(url), ok ? std::move(css) : std::string("\x01" "failed"));
                }
                XApplication::post([this, page, got_sheets = std::move(got_sheets), mine] {
                    if (generation_.load() != mine) return;
                    for (const auto& [url, css] : got_sheets) {
                        const bool ok = css != "\x01" "failed";
                        if (!page->sheets.count(url)) page->sheets[url] = ok ? css : std::string{};
                        if (page->script) page->script->sheetLoaded(url, ok);
                    }
                    if (page->script) (void)dirtied(page);
                    for (const auto& [url, css] : got_sheets)
                        if (css.find("@font-face") != std::string::npos) page->fonts_known = false;   // its fonts too
                    relayout_wanted_ = true;
                });
            });
        });
    }

    void setAddressField(std::shared_ptr<TextInputWidget> field) { address_ = std::move(field); }

    // A link's page in a new tab (a process of its own: see newTab), in front or, `behind`,
    // behind this one (Ctrl+click, a middle click: as browsers on Windows do).
    void openInTab(const std::string& href, bool behind = false) {
        Page* page = node_->page();
        const std::string url = web::resolveUrl(page ? page->base : currentUrl(), href);
        const web::Url u = web::parseUrl(url);
        if (u.scheme != "http" && u.scheme != "https") return;
        fbx::xkit::openTab(state({{url, 0}}, 0, 0), tabsChanged, behind);
    }

    // What the page's server sends for it, as text in a new tab (Ctrl+U, as in Chromium).
    // Asked for again: the page may have changed itself since.
    void viewSource() {
        const std::string url = currentUrl();
        if (keepable(url)) fbx::xkit::openTab(state({{std::string(kViewSource) + url, 0}}, 0, 0), tabsChanged);
    }
    // A "view-source:" address's page; any other as it is.
    [[nodiscard]] static std::string sourceOf(const std::string& url) {
        return url.starts_with(kViewSource) ? url.substr(kViewSource.size()) : url;
    }

    // Find on the page (Ctrl+F): passed to the page, which lights what it finds.
    void find(const std::string& query) { node_->find(query); }
    void findStep(int step) { node_->findStep(step); }
    void endFind() { node_->endFind(); }
    [[nodiscard]] std::pair<size_t, size_t> findCount() { return node_->findCount(); }

    // ── Zoom (Ctrl+plus, Ctrl+minus, Ctrl+0, Ctrl+wheel) ──
    // Edge's steps. Each site's kept (AppSettings "zoom-sites": "host=125,host=90", the
    // latest first, as many as fit), and a page from there is shown at it.
    static constexpr float kZoomSteps[] = {0.25f, 0.33f, 0.5f, 0.67f, 0.75f, 0.8f, 0.9f, 1.0f, 1.1f,
                                           1.25f, 1.5f, 1.75f, 2.0f, 2.5f, 3.0f, 4.0f, 5.0f};
    [[nodiscard]] static float zoom() { return g_zoom; }
    void zoomStep(int step) {
        size_t i = 0;   // the step nearest the zoom now
        for (size_t k = 1; k < std::size(kZoomSteps); ++k)
            if (std::fabs(kZoomSteps[k] - g_zoom) < std::fabs(kZoomSteps[i] - g_zoom)) i = k;
        const long to = std::clamp(static_cast<long>(i) + step, 0L, static_cast<long>(std::size(kZoomSteps)) - 1);
        setZoom(kZoomSteps[static_cast<size_t>(to)], true);
    }
    void zoomReset() { setZoom(default_zoom_, true); }
    [[nodiscard]] float defaultZoom() const { return default_zoom_; }
    void setZoom(float zoom, bool remember) {
        if (remember) rememberZoom(zoomSite(currentUrl()), zoom);
        if (zoom == g_zoom) return;
        node_->zoomTo(zoom);
        int w = 0, h = 0;
        XApplication::windowSize(w, h);
        if (w > 0 && h > 0) windowResized(w, h);   // (its scripts told the viewport's new size)
    }
    // Whose zoom a page has: its host ("" for a file or a blank page: those stay at 100%).
    static std::string zoomSite(const std::string& url) {
        const web::Url u = web::parseUrl(url);
        if (u.scheme != "http" && u.scheme != "https") return {};
        return u.authority;
    }
    // Downloads: the compositor keeps them (a tab may close); the list shown is asked for
    // every half second while one's coming or the list is open.
    std::vector<fbx::xkit::DownloadInfo> downloads_;
    bool downloads_open_ = false;      // the list shown
    bool downloads_asking_ = false;    // a listDownloads unanswered
    std::chrono::steady_clock::time_point downloads_asked_;
    std::function<void()> on_downloads;   // main(): the list and its button shown anew
    [[nodiscard]] const std::vector<fbx::xkit::DownloadInfo>& downloads() const { return downloads_; }
    [[nodiscard]] bool downloadsOpen() const { return downloads_open_; }
    // Ctrl+P: the desktop's print window for the page, once its print-only style sheets
    // are here (a few seconds at most). The PDF's made when Print is pressed, for the
    // paper chosen.
    void print() {
        if (!node_->page() || print_waiting_) return;
        print_waiting_ = true;
        print_asked_ = std::chrono::steady_clock::now();
        checkPrint();
    }
    void checkPrint() {
        if (!print_waiting_) return;
        if (node_->printSheetsComing() > 0 && std::chrono::steady_clock::now() - print_asked_ < std::chrono::seconds(3)) {
            XApplication::wakeIn(150);
            return;
        }
        print_waiting_ = false;
        const std::string url = currentUrl();
        const std::string title = node_->title().empty() ? url : node_->title();
        fbx::xkit::Print::document(title, {}, [this, title, url](const fbx::xkit::Print::Job& job, std::string& error) {
            return node_->printPdf(job.paper, job.range, title, url, error);
        });
    }
    bool print_waiting_ = false;
    std::chrono::steady_clock::time_point print_asked_{};

    void showDownloads(bool open) {
        downloads_open_ = open;
        if (open && library_ != Library::Closed) showLibrary(Library::Closed);
        refreshDownloads();
        if (on_downloads) on_downloads();
    }
    // Bookmarks and history, as Edge has them (the compositor keeps them, for every tab):
    // the star in the address field or Ctrl+D, the list under Favourites (Ctrl+Shift+O)
    // or History (Ctrl+H), and what's suggested as an address is typed.
    enum class Library { Closed, Favourites, History, Settings };
    std::vector<fbx::xkit::webdata::Page> bookmarks_, history_shown_, suggestions_;
    Library library_ = Library::Closed;
    std::string history_query_;
    uint32_t suggest_asked_ = 0;          // (an answer to an older one is dropped)
    int suggestion_ = -1;                 // the one picked with the arrows; -1 none
    std::function<void()> on_library;     // main(): the star, and the list if it's open
    std::function<void()> on_suggestions;
    [[nodiscard]] Library library() const { return library_; }
    [[nodiscard]] const std::vector<fbx::xkit::webdata::Page>& bookmarkList() const { return bookmarks_; }
    [[nodiscard]] const std::vector<fbx::xkit::webdata::Page>& historyShown() const { return history_shown_; }
    [[nodiscard]] const std::vector<fbx::xkit::webdata::Page>& suggestions() const { return suggestions_; }
    [[nodiscard]] int suggestion() const { return suggestion_; }
    [[nodiscard]] static bool keepable(const std::string& url) {
        return url.starts_with("http://") || url.starts_with("https://");
    }
    [[nodiscard]] bool bookmarked(const std::string& url) const {
        return std::any_of(bookmarks_.begin(), bookmarks_.end(), [&](const auto& b) { return b.url == url; });
    }
    void libraryChanged() {
        if (on_library) on_library();
        XApplication::requestFrame();
    }
    void loadBookmarks() {
        fbx::xkit::webdata::bookmarks([this](std::vector<fbx::xkit::webdata::Page> list) {
            bookmarks_ = std::move(list);
            libraryChanged();
        });
    }
    void refreshHistory() {
        fbx::xkit::webdata::history(history_query_, 14, [this, asked = history_query_](std::vector<fbx::xkit::webdata::Page> list) {
            if (asked != history_query_) return;
            history_shown_ = std::move(list);
            libraryChanged();
        });
    }
    // Another tab, or this one, changed them.
    void webDataChanged() {
        loadBookmarks();
        if (library_ == Library::History) refreshHistory();
    }
    void toggleBookmark() {
        const std::string url = currentUrl();
        if (!keepable(url)) return;
        const bool add = !bookmarked(url);
        // Shown at once; what's kept comes back with the broadcast.
        if (add) bookmarks_.push_back({url, node_->title(), 0, 0, true});
        else std::erase_if(bookmarks_, [&](const auto& b) { return b.url == url; });
        libraryChanged();
        fbx::xkit::webdata::setBookmark(url, node_->title(), add, [this](bool ok) { if (!ok) loadBookmarks(); });
    }
    void removeBookmark(const std::string& url) {
        std::erase_if(bookmarks_, [&](const auto& b) { return b.url == url; });
        libraryChanged();
        fbx::xkit::webdata::setBookmark(url, {}, false, [this](bool ok) { if (!ok) loadBookmarks(); });
    }
    void forgetPage(const std::string& url) {   // "" all
        if (url.empty()) history_shown_.clear();
        else std::erase_if(history_shown_, [&](const auto& h) { return h.url == url; });
        libraryChanged();
        fbx::xkit::webdata::forget(url);
    }
    void showLibrary(Library which) {
        library_ = which;
        if (which != Library::Closed && downloads_open_) showDownloads(false);
        if (which == Library::History) refreshHistory();
        else if (which == Library::Favourites) loadBookmarks();
        else if (which == Library::Settings) loadSettings();
        cookies_asked_ = false;
        cleared_.clear();
        libraryChanged();
    }
    void searchHistory(const std::string& words) {
        history_query_ = words;
        refreshHistory();
    }
    void suggestFor(const std::string& typed) {
        const uint32_t asked = ++suggest_asked_;
        suggestion_ = -1;
        if (typed.find_first_not_of(' ') == std::string::npos) {
            hideSuggestions();
            return;
        }
        fbx::xkit::webdata::suggest(typed, 6, [this, asked](std::vector<fbx::xkit::webdata::Page> list) {
            if (asked != suggest_asked_) return;
            suggestions_ = std::move(list);
            if (on_suggestions) on_suggestions();
            XApplication::requestFrame();
        });
    }
    void hideSuggestions() {
        ++suggest_asked_;
        suggestion_ = -1;
        if (suggestions_.empty()) return;
        suggestions_.clear();
        if (on_suggestions) on_suggestions();
        XApplication::requestFrame();
    }
    void pickSuggestion(int step) {
        if (suggestions_.empty()) return;
        const int n = static_cast<int>(suggestions_.size());
        suggestion_ = (suggestion_ + 1 + step + n + 1) % (n + 1) - 1;   // (after the last, what was typed)
        if (address_) address_->setText(suggestion_ >= 0 ? suggestions_[static_cast<size_t>(suggestion_)].url : typed_);
        if (on_suggestions) on_suggestions();
        XApplication::requestFrame();
    }
    std::string typed_;                   // what was typed, before the arrows picked one
    void typed(const std::string& text) {
        typed_ = text;
        suggestFor(text);
    }

    // Typing in the address field goes first. The page's heavy work (a page come to be
    // shown, laying it out again, its scripts) runs on this thread too: a big page's took
    // most of a second, keys waiting behind it. While an address is being typed (the
    // field has the keys, and what's in it isn't the page's), that work waits; Enter, Esc
    // or a click on the page ends it.
    std::string address_shown_;           // what showAddress put there
    std::vector<std::function<void()>> held_;   // in the order they came
    bool holdForTyping() {
        if (!address_) return false;
        const auto focused = XApplication::getFocusedElement();
        return focused && focused->sourceWidget() == address_ && address_->text() != address_shown_;
    }
    // Esc in the address field: the page's address back (as Edge).
    void revertAddress() { showAddress(currentUrl(), true); }
    void whenNotTyping(std::function<void()> work) {
        if (!held_.empty() || holdForTyping()) held_.push_back(std::move(work));
        else work();
    }
    void refreshDownloads() {
        if (downloads_asking_) return;
        downloads_asking_ = true;
        downloads_asked_ = std::chrono::steady_clock::now();
        fbx::xkit::listDownloads([this](std::vector<fbx::xkit::DownloadInfo> list) {
            downloads_asking_ = false;
            downloads_ = std::move(list);
            openFinished();
            if (on_downloads) on_downloads();
            XApplication::requestFrame();
        });
    }
    [[nodiscard]] bool downloadsComing() const {
        return std::any_of(downloads_.begin(), downloads_.end(),
                           [](const fbx::xkit::DownloadInfo& d) { return d.state == fbx::shared::DownloadState::Active; });
    }
    void watchDownloads() {
        if (!downloads_open_ && !downloadsComing() && to_open_.empty()) return;
        constexpr auto kEvery = std::chrono::milliseconds(500);
        if (std::chrono::steady_clock::now() - downloads_asked_ >= kEvery) refreshDownloads();
        XApplication::wakeIn(static_cast<double>(kEvery.count()));
    }
    // A file to keep, into the Downloads folder (`name`: what it's called, if it says).
    // `open`: opened in its app once it's here (a PDF gone to), the list not opened for it.
    // (One to open, a PDF shown, isn't asked about: it goes in Downloads, as Edge's.)
    void download(const std::string& url, const std::string& name, bool open = false) {
        fbx::xkit::startDownload(url, name, true, [this, open](std::optional<fbx::xkit::DownloadInfo> d) {
            if (!d) {
                std::fprintf(stderr, "[download] couldn't start\n");
                return;
            }
            if (d->id == 0) {
                std::fprintf(stderr, "[download] no place picked\n");
                return;
            }
            std::fprintf(stderr, "[download] %u%s%s\n", d->id, open ? " (to open)" : "", told(d->name).c_str());
            downloads_.insert(downloads_.begin(), *d);
            if (open) {
                to_open_.push_back(d->id);
                openFinished();
                XApplication::wakeIn(500);
            } else {
                showDownloads(true);   // (as Edge: the list opens, showing it coming)
            }
        }, ask_where_ && !open);
    }
    // The downloads to open once here: opened when they are (gone, if they failed).
    void openFinished() {
        std::erase_if(to_open_, [&](uint32_t id) {
            const auto d = std::find_if(downloads_.begin(), downloads_.end(), [&](const fbx::xkit::DownloadInfo& i) { return i.id == id; });
            if (d == downloads_.end()) return false;
            if (d->state == fbx::shared::DownloadState::Active) return false;
            if (d->state == fbx::shared::DownloadState::Done) {
                std::fprintf(stderr, "[download] %u opened\n", id);
                fbx::xkit::openDownload(id, true);
            }
            return true;
        });
    }
    std::vector<uint32_t> to_open_;
    // What was gone to is a file: it's downloaded, and the page that was here stays.
    // (`was_new`: gone to anew, its place in history just made.)
    void downloadInstead(const Resource& got, bool was_new) {
        // A PDF shown, as Edge shows one: in the PDF Viewer, once it's here (kept in
        // Downloads). One the site says is to keep is only downloaded.
        const std::string type = got.content_type.substr(0, got.content_type.find(';'));
        const bool pdf = !got.download_attachment && (type == "application/pdf" || type == "application/x-pdf");
        download(got.final_url, got.download_name, pdf);
        // The page that sent us to it by itself ("your download starts now"): still there,
        // or, this being a new process, before what's shown for the file.
        if (replaced_ && index_ < history_.size()) {
            if (node_->page()) history_[index_] = *replaced_;
            else history_.insert(history_.begin() + static_cast<long>(index_++), *replaced_);
        }
        replaced_.reset();
        bool dropped = false;   // its place in history
        if (was_new && index_ > 0 && index_ < history_.size()) {
            history_.erase(history_.begin() + static_cast<long>(index_));
            --index_;
            dropped = true;
        }
        if (node_->page()) {
            showAddress(currentUrl());
            XApplication::setTitle(tabTitle());
            return;
        }
        if (dropped) {   // (a new process for it: the page before, again)
            navigate(history_[index_].url, Mode::History);
            return;
        }
        auto page = std::make_shared<Page>();
        page->url = got.final_url;
        std::string name = got.download_name.empty() ? got.final_url : got.download_name;
        const std::string style = "<style>body{font-family:sans-serif;margin:64px;color:#333}h1{font-size:24px;font-weight:600}p{color:#666;word-break:break-all}</style>";
        page->doc = web::parseHtml(pdf ? "<!doctype html><title>" + escapeHtml(fbx::xkit::tr("Opening in PDF Viewer")) + "</title>" + style + "<h1>" +
                                         escapeHtml(fbx::xkit::trf("Opening {0} in PDF Viewer", {name})) + "</h1><p>" + escapeHtml(fbx::xkit::tr("It's kept in your Downloads folder.")) + "</p>"
                                       : "<!doctype html><title>" + escapeHtml(fbx::xkit::tr("Downloading")) + "</title>" + style + "<h1>" +
                                         escapeHtml(fbx::xkit::trf("Downloading {0}", {name})) + "</h1><p>" + escapeHtml(fbx::xkit::tr("It goes to your Downloads folder.")) + "</p>", web::ParseOptions{});
        page->base = findBase(*page->doc, page->url);
        install(page, 0);
    }

    // The sites' zooms, when they've come; each page's, once it's shown.
    void loadZooms() {
        loadSettings();
        zooms_loaded_ = true;   // (none kept: no answer comes)
        AppSettings::load("zoom-sites", [this](const std::string& v) {
            site_zooms_.clear();
            size_t at = 0;
            while (at < v.size()) {
                size_t end = v.find(',', at);
                if (end == std::string::npos) end = v.size();
                const std::string_view item(v.data() + at, end - at);
                if (const size_t eq = item.find('='); eq != std::string_view::npos && eq > 0) {
                    const int pct = std::atoi(std::string(item.substr(eq + 1)).c_str());
                    if (pct >= 25 && pct <= 500) site_zooms_.emplace_back(std::string(item.substr(0, eq)), pct / 100.0f);
                }
                at = end + 1;
            }
            zooms_loaded_ = true;
            zoom_site_shown_.reset();   // (the page now shown: at its site's)
            XApplication::requestFrame();
        });
    }
    // Settings (the panel's third part), kept in AppSettings: the zoom for pages no site's
    // zoom is kept for ("zoom-default", a percentage), and whether each download asks
    // where it goes ("ask-where", "1"). Asked again as each new site is shown: another
    // tab may have changed them.
    void loadSettings() {
        AppSettings::load("zoom-default", [this](const std::string& v) {
            const int pct = std::atoi(v.c_str());
            const float z = pct >= 25 && pct <= 500 ? pct / 100.0f : 1.0f;
            if (z == default_zoom_) return;
            default_zoom_ = z;
            zoom_site_shown_.reset();   // (the page shown: at it, unless its site has its own)
            if (on_library) on_library();
            XApplication::requestFrame();
        });
        AppSettings::load("search-engine", [this](const std::string& v) {
            if (v == engine_) return;
            engine_ = v;
            if (on_library) on_library();
        });
        loadHome();
        loadCameraSites([this](bool changed) {
            if (changed && on_library) on_library();
        });
        AppSettings::load("ask-where", [this](const std::string& v) {
            if ((v == "1") == ask_where_) return;
            ask_where_ = v == "1";
            if (on_library) on_library();
        });
    }
    // The home page ("home-page": an address; none is the New tab page), and whether the
    // Browser starts with it ("start-with", "home") or with a New tab.
    void loadHome() {
        AppSettings::load("home-page", [this](const std::string& v) {
            const std::string url = keepable(v) ? v : std::string{};
            if (url == home_page_) return;
            home_page_ = url;
            if (on_library) on_library();
        });
        const auto known = [this] {
            start_known_ = true;
            if (auto then = std::exchange(once_start_known_, {})) then();
        };
        AppSettings::load("start-with", [this, known](const std::string& v) {
            const struct Then { const decltype(known)& f; ~Then() { f(); } } then{known};
            if ((v == "home") == start_home_) return;
            start_home_ = v == "home";
            if (on_library) on_library();
        }, known);
    }
    [[nodiscard]] const std::string& homePage() const { return home_page_; }
    [[nodiscard]] bool startsHome() const { return start_home_; }
    // An address AppSettings has the room for.
    [[nodiscard]] static bool canBeHome(const std::string& url) {
        return keepable(url) && url.size() < sizeof(fbx::shared::AppSetting::value_);
    }
    void setHomePage(const std::string& url) {
        if (!url.empty() && !canBeHome(url)) return;
        home_page_ = url;
        AppSettings::save("home-page", url);
        if (on_library) on_library();
    }
    void setStartsHome(bool home) {
        start_home_ = home;
        AppSettings::save("start-with", home ? "home" : "new-tab");
        if (on_library) on_library();
    }
    void setDefaultZoom(int step) {
        size_t i = 0;
        for (size_t k = 1; k < std::size(kZoomSteps); ++k)
            if (std::fabs(kZoomSteps[k] - default_zoom_) < std::fabs(kZoomSteps[i] - default_zoom_)) i = k;
        const long to = std::clamp(static_cast<long>(i) + step, 0L, static_cast<long>(std::size(kZoomSteps)) - 1);
        default_zoom_ = kZoomSteps[static_cast<size_t>(to)];
        AppSettings::save("zoom-default", std::to_string(std::lround(default_zoom_ * 100)));
        zoom_site_shown_.reset();
        if (on_library) on_library();
        XApplication::requestFrame();
    }
    [[nodiscard]] bool askWhere() const { return ask_where_; }
    [[nodiscard]] const char* engineName() const { return engine().name; }
    [[nodiscard]] static std::vector<std::pair<std::string, std::string>> engines() {   // (name, id)
        std::vector<std::pair<std::string, std::string>> out;
        for (const auto& e : kEngines) out.emplace_back(e.name, e.id);
        return out;
    }
    void setEngine(const std::string& id) {
        engine_ = id;
        AppSettings::save("search-engine", engine_);
        if (on_library) on_library();
    }
    [[nodiscard]] const std::string& cleared() const { return cleared_; }
    void setAskWhere(bool ask) {
        ask_where_ = ask;
        AppSettings::save("ask-where", ask ? "1" : "0");
        if (on_library) on_library();
    }
    // Clearing, from the settings: what was cleared said there for a while.
    std::string cleared_;
    bool cookies_asked_ = false;   // "Clear cookies" pressed once: again to clear them
    void sayCleared(std::string what) {
        cleared_ = fbx::xkit::tr(what);
        if (on_library) on_library();
    }
    void clearHistory() {
        forgetPage({});
        sayCleared("History cleared");
    }
    void clearCookies() {
        if (!std::exchange(cookies_asked_, true)) {
            sayCleared("Signs you out and clears what sites saved: press Clear cookies again");
            return;
        }
        cookies_asked_ = false;
        fbx::xkit::clearCookies([this](bool ok) {
            sayCleared(ok ? "Cookies cleared: you're signed out of sites" : "Couldn't clear cookies");
            std::fprintf(stderr, "[settings] cookies %s\n", ok ? "cleared" : "not cleared");
        });
    }

    void clearKeptFiles() {
        fbx::xkit::clearKeptFiles([this](bool ok) {
            sayCleared(ok ? "Saved files cleared" : "Couldn't clear the saved files");
            std::fprintf(stderr, "[settings] saved files %s\n", ok ? "cleared" : "not cleared");
        });
    }

    void rememberZoom(const std::string& site, float zoom) {
        if (site.empty()) return;
        std::erase_if(site_zooms_, [&](const auto& e) { return e.first == site; });
        if (zoom != default_zoom_) site_zooms_.emplace(site_zooms_.begin(), site, zoom);
        zoom_site_shown_ = site;
        std::string v;
        for (const auto& [host, z] : site_zooms_) {
            std::string item = host + "=" + std::to_string(std::lround(z * 100));
            if (v.size() + item.size() + 1 > 215) break;   // (AppSettings' most; the oldest go)
            if (!v.empty()) v += ',';
            v += item;
        }
        AppSettings::save("zoom-sites", v);
    }
    // Each frame: a page from another site shown at that site's zoom.
    void zoomForSite() {
        if (!zooms_loaded_) return;
        const std::string site = zoomSite(currentUrl());
        if (zoom_site_shown_ && *zoom_site_shown_ == site) return;
        if (zoom_site_shown_) loadSettings();   // (not on the first: loadZooms just asked)
        zoom_site_shown_ = site;
        float zoom = default_zoom_;
        for (const auto& [host, z] : site_zooms_)
            if (host == site) zoom = z;
        setZoom(zoom, false);
    }

    // A blank new tab (Ctrl+T, the + button), a process of its own.
    void newTab() {
        fbx::xkit::openTab(state({{kNewTab, 0}}, 0, 0), tabsChanged);
    }

    // The tab closed last, open again (Ctrl+Shift+T) with its history, after this one.
    void reopenClosedTab() {
        fbx::xkit::reopenClosedTab([](std::optional<std::string> state) {
            if (state) fbx::xkit::openTab(*state, tabsChanged);
        });
    }

    // As the Browser starts: with no address, a New tab or the home page. The tabs open when
    // it last ended suddenly are asked about, not opened by themselves (as Chromium does);
    // a window that was closed leaves none.
    void begin(bool here) {
        askAboutLostTabs();
        if (!here) return;
        auto page = [this] {
            if (start_home_ && !home_page_.empty()) return navigate(home_page_, Mode::New);
            navigate(kNewTab, Mode::New);
            if (address_) XApplication::focusWidget(address_);
        };
        // Which way it starts is another service's to say, and may come later.
        if (start_known_) return page();
        once_start_known_ = std::move(page);
        fbx::aside([this] {   // (never said: as if nothing was chosen)
            std::this_thread::sleep_for(std::chrono::seconds(2));
            XApplication::post([this] {
                if (auto then = std::exchange(once_start_known_, {})) then();
            });
        });
    }
    std::function<void(size_t tabs)> on_lost_tabs;   // how many there are to ask about; 0: no more
    // (Asked again by the process that takes this one's place, going on to another site.)
    void askAboutLostTabs() {
        fbx::xkit::restoreSession([this](std::vector<std::string> states) {
            if (states.empty()) return;
            onlyPages(states);
            if (states.empty()) return fbx::xkit::restoreSession([](auto) {});   // (nothing worth asking about)
            std::fprintf(stderr, "[session] %zu tab(s) from a sudden end\n", states.size());
            if (on_lost_tabs) on_lost_tabs(states.size());
        }, true);
    }
    void answerLostTabs(bool open) {
        if (on_lost_tabs) on_lost_tabs(0);
        fbx::xkit::restoreSession([this, open](std::vector<std::string> states) {
            onlyPages(states);   // (as many as were asked about)
            if (open && !states.empty()) restoreTabs(currentUrl() == kNewTab && history_.size() == 1, std::move(states));
        });
    }
    // Not the New tabs nothing was done in: the one that asked, ended suddenly too, is among them.
    static void onlyPages(std::vector<std::string>& states) {
        onlyWhole(states);
        std::erase_if(states, [](const std::string& s) { return s.find(" http") == std::string::npos; });
    }
    // Only what restore() would take (saved by a version that kept more, or damaged).
    static void onlyWhole(std::vector<std::string>& states) {
        std::erase_if(states, [](const std::string& st) {
            std::vector<std::string> lines;
            for (size_t at = 0; at < st.size() && lines.size() < 1004;) {
                size_t eol = st.find('\n', at);
                if (eol == std::string::npos) eol = st.size();
                lines.push_back(st.substr(at, eol - at));
                at = eol + 1;
            }
            if (lines.size() < 4 || lines[0] != kHandoffMagic) return true;
            const size_t index = std::strtoul(lines[2].c_str(), nullptr, 10);
            if (index + 3 >= lines.size()) return true;
            const std::string& entry = lines[index + 3];
            const size_t space = entry.find(' ');
            const std::string url = space == std::string::npos ? std::string{} : entry.substr(space + 1);
            return !keepable(url) && url != kNewTab;
        });
    }
    // `here`: the first in this tab's place (a New tab nothing was done in); the others behind.
    void restoreTabs(bool here, std::vector<std::string> states) {
        onlyWhole(states);
        // One at a time (the compositor starts a few at once at most), each right after
        // this one: the last first, so they're in their order. This tab's own page is the
        // last to be gone to: another process may take this one's place for it.
        auto rest = std::make_shared<std::vector<std::string>>(std::move(states));
        auto next = std::make_shared<std::function<void()>>();
        *next = [this, here, rest, weak = std::weak_ptr<std::function<void()>>(next)] {
            if (rest->empty()) return tabsChanged(true);
            std::string s = std::move(rest->back());
            rest->pop_back();
            if (here && rest->empty()) {
                tabsChanged(true);
                if (restore(s)) navigate(history_[index_].url, Mode::History);
                return;
            }
            fbx::xkit::openTab(waiting(std::move(s)), [weak](bool) { if (auto n = weak.lock()) (*n)(); }, true);
        };
        pending_restore_ = next;
        (*next)();
    }
    std::shared_ptr<std::function<void()>> pending_restore_;


    // A tab from last time opened behind loads once it's looked at (as Edge's do): all at
    // once, six of 11st.co.kr took most of the machine for a while, and 4 GB. Its state says
    // so after the bounces, where a Browser that doesn't know of it sees nothing.
    static constexpr std::string_view kWaits = " wait";
    [[nodiscard]] static std::string waiting(std::string state) {
        const size_t at = state.find('\n');
        const size_t end = at == std::string::npos ? at : state.find('\n', at + 1);
        if (end != std::string::npos && state.find(' ', at) > end) state.insert(end, kWaits);
        return state;
    }
    [[nodiscard]] static bool isWaiting(const std::string& state) {
        const size_t at = state.find('\n');
        const size_t end = at == std::string::npos ? at : state.find('\n', at + 1);
        return end != std::string::npos && std::string_view(state).substr(at, end - at).ends_with(kWaits);
    }
    // (A window opened behind is in front for a moment, till the one before it is again.)
    void loadsIn(std::chrono::milliseconds ms) {
        loads_at_ = std::chrono::steady_clock::now() + ms;
        XApplication::wakeIn(static_cast<double>(ms.count()));
    }
    void loadIfShown() {
        if (!waits_ || hidden_) return;
        if (const auto left = loads_at_ - std::chrono::steady_clock::now(); left > left.zero()) {
            XApplication::wakeIn(std::chrono::duration<double, std::milli>(left).count() + 1);
            return;
        }
        navigate(history_[index_].url, Mode::History);
    }
    bool waits_ = false;   // nothing loaded yet: once it's looked at
    std::chrono::steady_clock::time_point loads_at_{};

    // Started to carry on from another process ("xweb-handoff:<token>"): its history,
    // and the page it was going to.
    void takeOver(const std::string& token) {
        XApplication::setTitle(fbx::xkit::tr("Loading..."));
        fbx::xkit::takeBrowsing(token, [this](std::optional<std::string> state) {
            if (!state || !restore(*state)) {
                XApplication::setTitle(fbx::xkit::tr("Web"));
                return;
            }
            keep_bounces_ = true;
            const std::string& url = history_[index_].url;
            if (isWaiting(*state) && url != kNewTab) {
                // Nothing of it loaded yet, only its address: kept, as it was.
                waits_ = true;
                loadsIn(std::chrono::milliseconds(1500));
                showAddress(url);
                XApplication::setTitle(web::parseUrl(sourceOf(url)).authority);
                fbx::xkit::saveTabState(this->state(history_, index_, bounces_));
            } else {
                navigate(url, Mode::History);
                if (url == kNewTab && address_) XApplication::focusWidget(address_);
            }
            tabsChanged();   // (this process's place in the group is known now)
            askAboutLostTabs();
        });
    }

    void go(const std::string& typed) {
        const std::string url = normalize(typed);
        if (url.empty()) return;
        if (address_) address_shown_ = address_->text();   // (done typing: the field's to show where it goes)
        navigate(url, Mode::New);
    }

    void follow(const std::string& href) {
        Page* page = node_->page();
        const std::string url = web::resolveUrl(page ? page->base : std::string{}, href);
        const web::Url target = web::parseUrl(url);
        // In-page links don't load anything.
        // (The page's address is what it has made it: a link to "#there" of /next, once it
        // has gone from /first to that by itself.)
        const std::string now = currentUrl();
        if (page && target.has_fragment && target.withoutFragment() == web::parseUrl(page->here(generation_.load()) ? now : page->url).withoutFragment()) {
            if (url != now) {
                pushHistory(url);
                history_[index_].page = generation_.load();
                if (page->script) history_[index_].at = page->script->fragmentChanged(url);
                showAddress(url);
            }
            scrollToFragment(target.fragment);
            XApplication::requestFrame();
            return;
        }
        if (target.scheme != "http" && target.scheme != "https" && target.scheme != "file") return;   // mailto:, javascript:
        navigate(url, Mode::New);
    }

    // Where we are, as the address bar would say it.
    [[nodiscard]] std::string currentUrl() const { return index_ < history_.size() ? history_[index_].url : std::string{}; }

    // A form submitted: GET goes where it points, POST sends its body there.
    void submit(const web::FormSubmission& sub) {
        if (sub.post) navigate(sub.url, Mode::New, sub);
        else navigate(sub.url, Mode::New);
    }
    // A form of the page sent where it's aimed (the submitter's formtarget, else the form's
    // target, else the page's <base target>): a frame of the page by that name loads it; the
    // window does for none, _self, _top or _parent. _blank, or a name no frame has, is a new
    // window: none here (no tabs), so the window, if the person sent it; a script's goes
    // nowhere, as a browser blocks a window not asked for. (hani.co.kr's Taboola sends its
    // reports by a form aimed at a hidden frame: the page was taken away for a JSON answer.)
    void submitAt(const Page& page, const web::Node* form, const web::Node* submitter, web::FormSubmission sub, bool by_person) {
        std::string target;
        if (submitter && submitter->attr("formtarget")) target = *submitter->attr("formtarget");
        else if (const std::string* t = form->attr("target")) target = *t;
        const web::Node* named = nullptr;
        bool have_base = false;
        if (page.doc) {
            std::vector<const web::Node*> todo{page.doc->root()};
            while (!todo.empty() && !named) {
                const web::Node* n = todo.back();
                todo.pop_back();
                if (!have_base && target.empty() && n->isHtml("base"))
                    if (const std::string* t = n->attr("target")) target = *t, have_base = true;
                if (!target.empty() && (n->isHtml("iframe") || n->isHtml("frame")))
                    if (const std::string* name = n->attr("name"); name && *name == target) named = n;
                todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
            }
        }
        std::string lower = target;
        for (char& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        // (Gone to after the event that sent it, not inside the script that did.)
        if (named) XApplication::post([this, named, sub = std::move(sub), mine = generation_.load()] {
            if (generation_.load() == mine) submitFrame(named, sub);   // (the page not gone on since)
        });
        else if (lower.empty() || lower == "_self" || lower == "_top" || lower == "_parent" || by_person) XApplication::post([this, sub = std::move(sub)] { submit(sub); });
    }

    // A frame's form sent: the frame loads what it answers (a POST's body kept for its loader).
    void submitFrame(const web::Node* iframe, const web::FormSubmission& sub) {
        if (sub.post) frame_posts_[iframe] = sub;
        else frame_posts_.erase(iframe);
        node_->navigateFrame(iframe, sub.url);
    }
    std::map<const web::Node*, web::FormSubmission> frame_posts_;   // frames' forms posted, for their loaders

    // An <iframe sandbox>'s words, for as long as its page runs; none: not sandboxed.
    static std::optional<std::string> sandboxOf(const web::Node* iframe) {
        const std::string* v = iframe ? iframe->attr("sandbox") : nullptr;
        return v ? std::optional<std::string>(" " + lowerCase(*v) + " ") : std::nullopt;
    }
    // A frame's script sends it elsewhere, or a form or link of it does: `others` are the
    // frames of the name `where`.
    void frameGoes(const Page& from, const web::Node* iframe, const std::vector<const web::Node*>& others, const web::FormSubmission& sub, const std::string& where, bool form,
                   bool again, const std::optional<std::string>& sandbox) {
        const auto may = [&](std::string_view word) { return !sandbox || sandbox->find(" " + std::string(word) + " ") != std::string::npos; };
        const std::string scheme = web::parseUrl(sub.url).scheme;
        const bool local = scheme == "file" && web::parseUrl(from.url).scheme == "file";
        if (scheme != "http" && scheme != "https" && !local && !(again && sub.url == kSrcdoc)) return;   // (what a frame's loader opens)
        if (form && !may("allow-forms")) return;
        const bool asked = std::chrono::steady_clock::now() - g_last_activation < std::chrono::seconds(5);
        const std::string to = lowerCase(where);
        if (to == "_top" || to == "_parent") {
            // The window: only when the person has just clicked (else an advert could take it).
            if (!asked || !(may("allow-top-navigation") || may("allow-top-navigation-by-user-activation"))) return;
            if (scheme == "http" || scheme == "https" || local) submit(sub);
            return;
        }
        if (to == "_blank") {
            if (asked && !sub.post && may("allow-popups") && (scheme == "http" || scheme == "https" || local)) {
                g_last_activation = {};   // (one a click)
                openInTab(sub.url);
            }
            return;
        }
        if (!to.empty() && to != "_self") {
            const std::string* own = iframe->attr("name");
            if (!(own && *own == where)) {
                if (others.empty()) return;   // (a window by that name: none here)
                iframe = others.front();
            }
        }
        // (Two pages sending each other on for ever would never leave the computer alone.)
        const auto now = std::chrono::steady_clock::now();
        FrameMoves& moves = frame_moves_[iframe];
        if (now - moves.since > std::chrono::seconds(10)) moves = {now, 0};
        if (++moves.count > 20) {
            if (moves.count == 21) std::fprintf(stderr, "[frame] goes on and on, stopped%s\n", told(sub.url).c_str());
            return;
        }
        if (again) {   // (the same page once more: what it was posted, posted again)
            node_->navigateFrame(iframe, sub.url);
            return;
        }
        submitFrame(iframe, sub);
    }
    struct FrameMoves {
        std::chrono::steady_clock::time_point since{};
        int count = 0;
    };
    std::map<const web::Node*, FrameMoves> frame_moves_;   // (only compared)

    // (After what the page has said of its own places, still to be heard.)
    void back() { XApplication::post([this] { travel(-1); }); }
    void forward() { XApplication::post([this] { travel(1); }); }
    [[nodiscard]] bool canGoBack() const { return index_ > 0 && index_ < history_.size(); }
    [[nodiscard]] bool canGoForward() const { return index_ + 1 < history_.size(); }
    std::function<void()> on_find;   // (the find box opened: main() has it)
    std::function<void()> on_field;   // (a script has moved the keyboard: the input method follows)
    [[nodiscard]] bool behind() const { return hidden_; }
    std::function<void(const std::shared_ptr<Page>&)> on_keys_to;   // (the keyboard to a frame: the page's element has it)
    // The Home button (and Alt+Home, as in Edge): the home page picked in Settings, or the
    // page a new tab starts with, with the favourites; where it is already, nothing.
    void home() {
        const std::string to = home_page_.empty() ? std::string(kNewTab) : home_page_;
        if (index_ < history_.size() && history_[index_].url == to) return;
        navigate(to, Mode::New);
    }
    void reload() {
        if (index_ < history_.size()) navigate(history_[index_].url, Mode::Reload);
    }

    // Once a frame: images arrive in bursts, and laying a page out for each would crawl.
    // The scripts of a page installed a frame ago.
    void runPendingScripts() {
        std::shared_ptr<Page> page = std::move(scripts_pending_);
        scripts_pending_.reset();
        if (!page || node_->page() != page.get()) return;   // gone on since
        startScripts(page);
        scripts_running_ = page;
        runSomeScripts();
    }

    // Some of them, then back to the event loop: a page with a hundred modules is drawn,
    // and answers, as they run (microsoft.com's took 14 seconds together).
    void runSomeScripts() {
        std::shared_ptr<Page> page = scripts_running_;
        if (!page || node_->page() != page.get() || !page->script) {
            scripts_running_.reset();
            return;
        }
        const bool done = page->script->runSome(50);
        if (dirtied(page)) node_->scriptChanged();
        if (!done) {
            XApplication::wakeIn(page->script->waitingForScript() ? 16 : 0);   // (it wakes us when it comes)
            return;
        }
        scripts_running_.reset();
        // The stylesheets fetched with the page are here: "load" at their <link>s (a style
        // preload's onload is how loadCSS makes it a stylesheet).
        if (page->script) {
            for (const auto& [url, css] : page->sheets) page->script->sheetLoaded(url, true);
            // Images that came while the page was shown without its scripts: their load
            // and error events weren't anyone's to have yet.
            for (const auto& [url, image] : page->images) page->script->imageLoaded(url, true);
            for (const std::string& url : page->failed_images) page->script->imageLoaded(url, false);
            if (dirtied(page)) node_->refresh();
        }
        noteRefresh(*page);
        handOffIfChallenged(*page);
        static const bool perf = std::getenv("XWEB_DEBUG_PERF") != nullptr;
        if (perf) std::fprintf(stderr, "[perf] load scripts run at %.0f ms\n",
                               std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - load_started_).count());
        XApplication::post([this] { XApplication::setTitle(tabTitle()); });
    }

    // <meta http-equiv="refresh" content="0; url=main/">: there, after so many seconds
    // (kyochon.com's front page is nothing else: it stayed blank). With no address (the
    // page again) it's left alone.
    void noteRefresh(const Page& page) {
        refresh_url_.clear();
        if (!page.doc) return;
        const auto lower = [](std::string v) {
            for (char& ch : v) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            return v;
        };
        std::vector<const web::Node*> todo{page.doc->root()};
        while (!todo.empty()) {
            const web::Node* n = todo.back();
            todo.pop_back();
            if (n->isHtml("body")) continue;   // (in the head, as browsers look)
            if (n->isHtml("meta")) {
                const std::string* eq = n->attr("http-equiv");
                const std::string* content = n->attr("content");
                if (eq && content && lower(*eq) == "refresh") {
                    const std::string& c = *content;
                    char* end = nullptr;
                    const double secs = std::strtod(c.c_str(), &end);
                    if (end == c.c_str() || !(secs >= 0) || secs > 3600) return;
                    std::string rest(end);
                    const std::string low = lower(rest);
                    const size_t u = low.find("url");
                    if (u == std::string::npos) return;
                    size_t at = rest.find('=', u);
                    if (at == std::string::npos) return;
                    std::string url = rest.substr(at + 1);
                    while (!url.empty() && (url.front() == ' ' || url.front() == '\'' || url.front() == '"')) url.erase(url.begin());
                    while (!url.empty() && (url.back() == ' ' || url.back() == '\'' || url.back() == '"' || url.back() == ';')) url.pop_back();
                    if (url.empty()) return;
                    refresh_url_ = web::resolveUrl(page.base, url);
                    refresh_at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int64_t>(secs * 1000));
                    refresh_replaces_ = secs <= 1;
                    refresh_gen_ = generation_.load();
                    XApplication::wakeIn(secs * 1000);
                    return;
                }
            }
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
    }
    // A page that's Cloudflare's check that this is a browser it knows ("Just a moment",
    // "Browser not supported": claude.ai's, among others): we don't pass it, and won't
    // pretend to be what we aren't, so the page goes to Chromium, where it does, once
    // a load (not on going back to it). The check is told by its own script.
    void handOffIfChallenged(const Page& page) {
        if (!page.doc || handed_off_.count(page.url)) return;
        std::vector<const web::Node*> todo{page.doc->root()};
        bool challenge = false;
        while (!todo.empty() && !challenge) {
            const web::Node* n = todo.back();
            todo.pop_back();
            if (n->isHtml("script")) {
                const std::string* src = n->attr("src");
                if (src && src->find("/cdn-cgi/challenge-platform/") != std::string::npos) challenge = true;
                for (const web::Node* c : n->children)
                    if (c->type == web::NodeType::Text && c->data.find("_cf_chl_opt") != std::string::npos) challenge = true;
            }
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
        if (!challenge) return;
        handed_off_.insert(page.url);
        XApplication::setTitle(fbx::xkit::tr("Opening in Chromium (this site checks the browser)"));
        openInChromium(page.url);
    }
    std::set<std::string> handed_off_;

    void refreshIfDue() {
        if (refresh_url_.empty()) return;
        if (refresh_gen_ != generation_.load()) {
            refresh_url_.clear();
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now < refresh_at_) {
            XApplication::wakeIn(std::chrono::duration<double, std::milli>(refresh_at_ - now).count());
            return;
        }
        const std::string url = std::move(refresh_url_);
        refresh_url_.clear();
        // (A redirect, at once: where it led takes its place, as Back would only bounce.)
        if (refresh_replaces_ && index_ < history_.size()) {
            replaceEntry(url);
        } else {
            navigate(url, Mode::New);
        }
    }

    // A frame with nothing but the page's timers to it: whether to lay out and draw.
    bool drawNeeded() {
        if (!node_->changedSinceDrawn()) return false;
        if (!node_->mayDraw()) {
            XApplication::wakeIn(node_->drawIn());
            return false;
        }
        return !node_->changedOnlyHidden();
    }

    // While a script runs (XApplication::setOnBreathe): the playing videos' new pictures, over
    // the page as it was last laid out. The scripts hear of them after (videoFrame). A YouTube
    // page's start keeps us for 200 ms at a time, some 15 s: its video was drawn 5 times a
    // second, the sound going on.
    bool videosMeanwhile() {
        static const bool off = std::getenv("XWEB_NO_VIDEO_MEANWHILE") != nullptr;   // (for measuring)
        if (off || hidden_) return false;
        // XWEB_DEBUG_IMAGES=1: how long the videos went without a look (a script's long step, or
        // styling, layout and drawing, which have no breath in them).
        static const bool debug = std::getenv("XWEB_DEBUG_IMAGES") != nullptr;
        if (debug) {
            static auto last = std::chrono::steady_clock::now();
            const auto now = std::chrono::steady_clock::now();
            if (const double ms = std::chrono::duration<double, std::milli>(now - last).count(); ms > 150) std::fprintf(stderr, "[video] no look for %.0f ms\n", ms);
            last = now;
        }
        bool any = false;
        const auto look = [&](Page& p) {
            for (const auto& [n, v] : p.videos)
                if (v && v->decoder && v->frame_due && v->shown_w && v->decoder->playing() && nextPicture(p, *v, n)) v->shown_early = any = true;
        };
        // (Put back however this is left: the count of XWEB_DEBUG_IMAGES goes by it.)
        struct Looking {
            bool& on;
            explicit Looking(bool& flag) : on(flag) { on = true; }
            ~Looking() { on = false; }
        } looking{looking_meanwhile_};
        if (const std::shared_ptr<Page> page = node_->sharedPage()) look(*page);
        for (const auto& [iframe, child] : node_->framePages()) look(*child);
        return any;
    }

    // This tab in front again, or behind another: its page's scripts told (and its frames').
    void setShown(bool shown) {
        hidden_ = !shown;
        if (shown) can_close_ = false;
        if (waits_ && shown) loadsIn(std::chrono::milliseconds(150));   // (there to stay: not on its way behind another)
        if (hidden_ && XApplication::isFullscreen()) XApplication::setFullscreen(false);   // (another tab, with its bars)
        const std::shared_ptr<Page> page = node_->sharedPage();
        if (!page || !page->script) return;
        page->script->setHidden(hidden_);
        for (const auto& [iframe, child] : node_->framePages())
            if (child->script && !child->live_in) child->script->setHidden(hidden_);
        if (dirtied(page)) node_->scriptChanged();
        if (shown) tabsChanged();
        if (shown && on_field) on_field();   // (its page may have moved the keyboard meanwhile)
    }

    // A page has the whole screen now, or not any more: the bars go, and it's told (and
    // its frames: the one that asked).
    void fullScreenChanged(bool on) {
        g_bars = on ? 0.0f : kToolbarHeight;
        if (!on) g_last_activation = {};   // (not again by the click it was asked for with)
        const std::shared_ptr<Page> page = node_->sharedPage();
        if (page && page->script) {
            page->script->fullScreenChanged(on);
            for (const auto& [iframe, child] : node_->framePages())
                if (child->script && !child->live_in) {
                    child->script->fullScreenChanged(on);
                    if (dirtied(child)) node_->frameChanged();
                }
            node_->scriptChanged();
        }
        int w = 0, h = 0;
        XApplication::windowSize(w, h);
        if (w > 0 && h > 0) windowResized(w, h);
    }
    // The pointer's held for a page (or a frame's) that asked, or not any more; and how it moves.
    void pointerHeld(bool on, bool by_page) {
        const std::shared_ptr<Page> page = pointer_page_.lock();
        if (!on) {
            pointer_page_.reset();
            if (!by_page) g_last_activation = {};   // (Esc: not held again before a click)
        }
        if (page && page->script) {
            page->script->pointerLockChanged(on);
            pageChanged(page);
        } else if (on) {
            XApplication::holdPointer(false);
        }
    }
    void pointerMoved(float dx, float dy) {
        const std::shared_ptr<Page> page = pointer_page_.lock();
        if (!page || !page->script) return;
        page->script->pointerMotion(dx / g_zoom, dy / g_zoom);
        pageChanged(page);
    }
    void pageChanged(const std::shared_ptr<Page>& page) {
        if (!dirtied(page)) return;
        if (page.get() == node_->page()) node_->scriptChanged();
        else node_->frameChanged();
    }
    std::weak_ptr<Page> pointer_page_;   // whose the held pointer is, or will be
    bool let_go_ = false;                // it's the page letting go, not Esc

    // Whose page is shown ("youtube.com").
    [[nodiscard]] std::string siteShown() const {
        const std::shared_ptr<Page> page = node_->sharedPage();
        const std::string from = page ? webOrigin(page->url) : std::string{};
        const size_t at = from.find("://");
        return at == std::string::npos ? std::string{} : from.substr(at + 3);
    }

    // The window's been resized: the page is laid out for it, and its scripts told.
    void windowResized(int w, int h) {
        const float width = static_cast<float>(w) / g_zoom, height = std::max(1.0f, static_cast<float>(h) - g_bars) / g_zoom;
        node_->resizeTo(width, height);
        // (Kept while its scripts run.)
        const std::shared_ptr<Page> page = node_->sharedPage();
        if (!page || !page->script) return;
        page->script->resized(width, height);
        if (dirtied(page)) node_->scriptChanged();
    }

    void onFrame() {
        loadIfShown();
        formsOnFrame();
        sayIfMayAsk();
        refreshIfDue();
        cameraFollowsPage();
        followTitle();
        zoomForSite();
        watchDownloads();
        checkPrint();
        if (holdForTyping()) return;   // (the page's work after a pause in the keys)
        if (!held_.empty())
            for (auto& work : std::exchange(held_, {})) work();
        static const char* debug_frames = std::getenv("XWEB_DEBUG_FRAMES");
        if (debug_frames && *debug_frames == '2') {
            static auto last = std::chrono::steady_clock::now();
            if (const auto t = std::chrono::steady_clock::now(); t - last > std::chrono::seconds(10)) {
                last = t;
                node_->dumpFrames();
            }
        }
        // A page shown last frame: its scripts now. (Something posted, so the loop comes
        // round again rather than wait for input.)
        if (scripts_pending_) {
            if (scripts_wait_frames_-- > 0) XApplication::post([] {});
            else runPendingScripts();
        } else if (scripts_running_) {
            runSomeScripts();
        }
        if (const auto again = node_->animate()) XApplication::wakeIn(*again);
        node_->followPageScroll();
        if (const auto due = node_->settle()) XApplication::wakeIn(std::min(*due, 1000.0));
        if (node_->slideOn()) XApplication::wakeIn(16);
        if (const auto again = node_->sweepRasters()) XApplication::wakeIn(*again);
        if (auto events = node_->takeAnimationEvents(); !events.empty())
            if (Page* page = node_->page(); page && page->script) {
                for (const web::Animator::Event& e : events)
                    page->script->animationEvent(const_cast<web::Node*>(e.node), e.type, e.name, e.elapsed, e.pseudo);
                if (dirtied(page)) node_->scriptChanged();
            }
        // Scrolled since the last frame: told once, before its frame's work.
        if (Page* page = node_->page(); page && page->script)
            if (const float x = node_->scrollX(), y = node_->scrollY(); y != page->told_scroll || x != page->told_across) {
                page->told_scroll = y;
                page->told_across = x;
                page->script->scrolled();
                if (dirtied(page)) node_->scriptChanged();
            }
        // Frames' scripts: some more of those starting, and the timers of the rest.
        for (const auto& [iframe, child] : node_->framePages()) {
            if (!child->script || child->live_in) continue;   // (a live one's scripts are its page's)
            child->script->setHidden(hidden_);   // (one made since it was hidden: so too)
            if (const auto it = std::find_if(frame_scripts_running_.begin(), frame_scripts_running_.end(), [&](const auto& w) { return w.lock() == child; });
                it != frame_scripts_running_.end()) {
                if (child->script->runSome(20)) frame_scripts_running_.erase(it);
                else XApplication::wakeIn(child->script->waitingForScript() ? 16 : 0);
            } else if (child->script->busy()) {
                node_->scriptTurn([&] { child->script->tick(child->script->framesDue() && node_->mayDraw()); });
            }
            if (dirtied(child)) node_->frameChanged();
            node_->noteFrames(*child);
            if (const auto due = child->script->dueIn()) XApplication::wakeIn(*due);
            if (const auto again = child->script->rest(untouchedFor())) XApplication::wakeIn(*again);
        }
        std::erase_if(frame_scripts_running_, [](const std::weak_ptr<Page>& w) { return w.expired(); });
        // The page's event loop: timers and animation frames.
        if (Page* page = node_->page(); page && page->script) {
            page->script->setHidden(hidden_);
            // Its animation frames when there may be a draw after them: started as long
            // before that as they've lately taken, so the draw comes when it may. (Begun
            // only once it could, each frame cost the wait, then the scripts, then the
            // draw: a page whose frames took 10 ms was drawn every 27.)
            const double lead = std::min(frame_scripts_ms_, 16.0);
            if (page->script->busy()) {
                const bool frames = page->script->framesDue() && node_->drawIn() <= lead + 0.5;
                const auto began = std::chrono::steady_clock::now();
                node_->scriptTurn([&] { page->script->tick(frames); });
                if (frames) {
                    const double took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
                    frame_scripts_ms_ = 0.75 * frame_scripts_ms_ + 0.25 * took;
                }
            }
            if (dirtied(page)) node_->scriptChanged();
            node_->noteFrames(*page);
            if (const auto due = page->script->dueIn())
                XApplication::wakeIn(std::max(*due, page->script->framesDue() ? std::max(0.0, node_->drawIn() - lead) : 0.0));
            if (const auto again = page->script->rest(untouchedFor())) XApplication::wakeIn(*again);
        }
        if (!relayout_wanted_ && !content_wanted_ && fonts_here_.empty()) return;
        const auto now = std::chrono::steady_clock::now();
        if (const auto since = now - last_relayout_; since < kRelayoutEvery) {
            XApplication::wakeIn(std::chrono::duration<double, std::milli>(kRelayoutEvery - since).count());
            return;
        }
        last_relayout_ = now;
        // The fonts come since, together: text's laid out again for them once, not for each.
        bool fonts = false;
        for (const auto& [url, bytes, whose] : std::exchange(fonts_here_, {}))
            if (web::addWebFontData(url, bytes) && generation_.load() == whose) fonts = true;
        if (fonts) node_->fontsChanged();
        const bool content = std::exchange(content_wanted_, false);
        if (std::exchange(relayout_wanted_, false)) node_->invalidate();
        else if (content) node_->contentCame();
    }

    [[nodiscard]] RenderWebPage& node() { return *node_; }

    // The user did something on the page; and how long ago that was, in ms.
    void touched() { touched_ = std::chrono::steady_clock::now(); }
    [[nodiscard]] double untouchedFor() const { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - touched_).count(); }

private:
    enum class Mode { New, Reload, History };

    std::chrono::steady_clock::time_point touched_ = std::chrono::steady_clock::now();

    bool hidden_ = false;       // another tab is in front of this one
    std::string refresh_url_;   // a <meta http-equiv=refresh>'s, and when
    std::chrono::steady_clock::time_point refresh_at_;
    bool refresh_replaces_ = false;
    uint64_t refresh_gen_ = 0;
    std::shared_ptr<Page> scripts_running_;   // its scripts are being run, a few at a time
    std::shared_ptr<Page> scripts_pending_;   // installed, its scripts not run yet
    std::vector<std::weak_ptr<Page>> frame_scripts_running_;   // frames' pages whose scripts are still starting
    int scripts_wait_frames_ = 0;
    double frame_scripts_ms_ = 0;   // what the page's animation frames have lately taken
    std::chrono::steady_clock::time_point load_started_ = std::chrono::steady_clock::now();

    struct Entry {
        std::string url;
        float scroll = 0;
        float across = 0;
        // The page loaded it's a place of (generation_ then; 0: none now), and which of its
        // own it is: gone to without loading, while that page is still here.
        uint64_t page = 0;
        size_t at = 0;
        // What was typed into its fields (web::formSnapshot), to be there when it's come back to.
        std::string form;
    };
    static constexpr size_t kMaxHistory = 900;   // (restore() takes 1000)

    // What's typed in the address field: an address, or words to search for with the
    // engine picked in Settings, as Chromium's: "example.com", "localhost:8000/x",
    // "192.168.0.1" and anything with a scheme are addresses; words, or one word with no
    // dot ("freebsd"), are searched for; "?" first searches whatever follows.
    struct SearchEngine { const char* name; const char* id; const char* url; };
    static constexpr SearchEngine kEngines[] = {
        {"Google", "google", "https://www.google.com/search?q="},
        {"Naver", "naver", "https://search.naver.com/search.naver?query="},
        {"Bing", "bing", "https://www.bing.com/search?q="},
        {"DuckDuckGo", "duckduckgo", "https://duckduckgo.com/?q="},
    };
    [[nodiscard]] const SearchEngine& engine() const {
        for (const auto& e : kEngines)
            if (engine_ == e.id) return e;
        return kEngines[1];   // (Naver: see engine_)
    }
    [[nodiscard]] static bool looksLikeAddress(const std::string& typed) {
        if (typed.find_first_of(" \t") != std::string::npos) return false;
        const web::Url parsed = web::parseUrl(typed);
        if (parsed.scheme == "http" || parsed.scheme == "https" || parsed.scheme == "file" || parsed.scheme == "about") return true;
        const size_t end = typed.find_first_of("/?#");
        std::string host = typed.substr(0, end);
        if (const size_t colon = host.rfind(':'); colon != std::string::npos) {
            const std::string port = host.substr(colon + 1);
            if (port.empty() || port.find_first_not_of("0123456789") != std::string::npos) return false;   // ("a:b": no)
            host.erase(colon);
        }
        if (host == "localhost") return true;
        const size_t dot = host.rfind('.');
        if (dot == std::string::npos || dot == 0 || dot + 1 >= host.size()) return false;
        const std::string last = host.substr(dot + 1);
        if (std::all_of(last.begin(), last.end(), [](unsigned char c) { return std::isdigit(c); }))
            return std::count(host.begin(), host.end(), '.') == 3;   // an IPv4 address
        // A top-level name: letters (or "xn--" for one in another script), two or more.
        return last.size() >= 2 && (last.starts_with("xn--") ||
               std::all_of(last.begin(), last.end(), [](unsigned char c) { return std::isalpha(c) || c >= 0x80; }));
    }
    [[nodiscard]] std::string searchFor(const std::string& words) const {
        std::string q;
        static const char* hex = "0123456789ABCDEF";
        for (unsigned char c : words) {
            if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') q += static_cast<char>(c);
            else if (c == ' ') q += '+';
            else { q += '%'; q += hex[c >> 4]; q += hex[c & 15]; }
        }
        return std::string(engine().url) + q;
    }
    [[nodiscard]] std::string normalize(std::string typed) const {
        const size_t begin = typed.find_first_not_of(" \t\n");
        if (begin == std::string::npos) return {};
        typed = typed.substr(begin, typed.find_last_not_of(" \t\n") - begin + 1);
        if (typed.starts_with('?')) {
            const std::string words = typed.substr(typed.find_first_not_of("? "));
            return words.empty() || typed.find_first_not_of("? ") == std::string::npos ? std::string{} : searchFor(words);
        }
        if (typed.starts_with(kViewSource)) {
            const std::string page = normalize(typed.substr(kViewSource.size()));
            return keepable(page) ? std::string(kViewSource) + page : std::string{};
        }
        if (!looksLikeAddress(typed)) return searchFor(typed);
        const web::Url parsed = web::parseUrl(typed);
        if (parsed.scheme == "http" || parsed.scheme == "https" || parsed.scheme == "file" || parsed.scheme == "about") return web::resolveUrl(typed, "");
        // "example.com" or "localhost:8000/x" mean the web, and "example.com:8000" isn't a scheme.
        return web::resolveUrl("https://" + typed, "");
    }

    // ── One process per site ──────────────────────────────────────────────────────
    // This process is the first site it went to: the compositor sends cookies for no
    // other (fetch_broker.cc), so that a page's script that took this process over
    // still can't read what another site shows its user. Going to another site starts
    // a new process with our history, which takes this window; this one then ends.
    static constexpr const char* kHandoffMagic = "xweb-handoff 1";
    static constexpr int kMaxBounces = 3;   // sites redirecting to each other: stay put

    [[nodiscard]] bool otherSite(const std::string& url) const {
        if (site_url_.empty() || handing_off_ || std::getenv("XWEB_NO_HANDOFF") || !XApplication::getBus()) return false;
        const std::string page = sourceOf(url);
        const web::Url u = web::parseUrl(page);
        return (u.scheme == "http" || u.scheme == "https") && !web::sameSite(site_url_, page);
    }

    // Goes to `url` in this entry's place.
    void replaceEntry(const std::string& url) {
        replaced_ = std::exchange(history_[index_], Entry{url, 0});
        navigate(url, Mode::History);
    }
    std::optional<Entry> replaced_;   // what was there, until there's a page (or a file: see downloadInstead)

    // "xweb-handoff 1\n<bounces>\n<index>\n" then "<scroll> <url>\n" an entry. After the
    // bounces, " <scroll> <url>" of the entry replaced, if it may be wanted back.
    [[nodiscard]] std::string state(const std::vector<Entry>& history, size_t index, int bounces, const std::optional<Entry>& replaced = {}) const {
        std::string out = std::string(kHandoffMagic) + "\n" + std::to_string(bounces);
        if (replaced) out += " " + std::to_string(static_cast<long>(replaced->scroll)) + " " + replaced->url;
        out += "\n" + std::to_string(index) + "\n";
        for (const Entry& e : history) out += std::to_string(static_cast<long>(e.scroll)) + " " + e.url + "\n";
        // Those scrolled across: "#across <which> <how far>".
        for (size_t i = 0; i < history.size(); ++i)
            if (history[i].across >= 1) out += "#across " + std::to_string(i) + " " + std::to_string(static_cast<long>(history[i].across)) + "\n";
        // What was typed into those pages' fields: "#form <which> <hex>", this one's first and then
        // the nearest, as long as there's room (an entry's own line begins with a number).
        std::vector<size_t> near;
        for (size_t i = 0; i < history.size(); ++i) if (!history[i].form.empty()) near.push_back(i);
        const auto far = [&](size_t i) { return i > index ? i - index : index - i; };
        std::ranges::sort(near, [&](size_t a, size_t b) { return far(a) < far(b); });
        size_t room = kMostForms;
        for (const size_t i : near) {
            const std::string& form = history[i].form;
            if (form.size() * 2 > room) continue;
            room -= form.size() * 2;
            out += "#form " + std::to_string(i) + " ";
            for (const unsigned char c : form) out += "0123456789abcdef"[c >> 4], out += "0123456789abcdef"[c & 15];
            out += "\n";
        }
        return out;
    }
    static constexpr size_t kMostForms = 96 * 1024;   // of a tab's state, 256 KB at most (tab_session.h)

    // What's in the shown page's fields, into its entry (as its scroll is, on leaving it); whether
    // that's other than it had.
    bool keepForm() {
        const std::shared_ptr<Page> page = node_ ? node_->sharedPage() : nullptr;
        if (!page || !page->doc || index_ >= history_.size() || history_[index_].page != generation_.load() || page->shown_as != generation_.load()) return false;
        form_seen_ = page->forms.version;
        std::string now = web::formSnapshot(page->doc->root(), page->forms);
        if (now == history_[index_].form) return false;
        history_[index_].form = std::move(now);
        return true;
    }
    // A little after the last change in a field: kept by the compositor too, for the tab opened
    // again (Ctrl+Shift+T) and for the next start after a sudden end. And the fields a page's
    // scripts made after it came get what was kept for them.
    void formsOnFrame() {
        const std::shared_ptr<Page> page = node_ ? node_->sharedPage() : nullptr;
        if (!page || !page->doc || page->shown_as != generation_.load()) return;
        const auto now = std::chrono::steady_clock::now();
        if (form_again_at_ && now >= *form_again_at_) {
            form_again_at_.reset();
            if (form_for_ == generation_.load() && index_ < history_.size() && !history_[index_].form.empty()) {
                const uint64_t before = page->forms.version;
                web::restoreFormSnapshot(page->doc->root(), page->forms, history_[index_].form);
                if (page->forms.version != before) { ++page->changes; node_->invalidate(); XApplication::requestFrame(); }
                form_seen_ = page->forms.version;
            }
        }
        if (page->forms.version == form_seen_) return;
        if (page->forms.version != form_changing_) { form_changing_ = page->forms.version; form_changed_at_ = now; }
        if (now - form_changed_at_ < std::chrono::milliseconds(800)) return XApplication::wakeIn(200);
        if (keepForm() && keepable(page->url)) fbx::xkit::saveTabState(state(history_, index_, bounces_));
    }
    uint64_t form_seen_ = 0, form_changing_ = 0, form_for_ = 0;
    std::chrono::steady_clock::time_point form_changed_at_{};
    std::optional<std::chrono::steady_clock::time_point> form_again_at_;
    std::string form_to_restore_;
    float across_to_restore_ = 0;   // (how far across it was, as its scroll)

    bool restore(const std::string& text) {
        std::vector<std::string> lines;
        for (size_t at = 0; at < text.size();) {
            size_t eol = text.find('\n', at);
            if (eol == std::string::npos) eol = text.size();
            lines.push_back(text.substr(at, eol - at));
            at = eol + 1;
        }
        if (lines.size() < 4 || lines[0] != kHandoffMagic) return false;
        std::vector<std::pair<size_t, std::string>> forms;
        std::vector<std::pair<size_t, float>> across;
        std::erase_if(lines, [&](const std::string& l) {
            if (!l.starts_with("#")) return false;
            if (l.starts_with("#across ")) {
                char* next = nullptr;
                const size_t which = std::strtoul(l.c_str() + 8, &next, 10);
                across.emplace_back(which, static_cast<float>(std::clamp(std::strtol(next, nullptr, 10), 0L, 1000000L)));
                return true;
            }
            const size_t space = l.find(' ', 6);
            if (!l.starts_with("#form ") || space == std::string::npos || (l.size() - space - 1) % 2 != 0) return true;   // (not known: left out)
            const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
            std::string form;
            for (size_t i = space + 1; i + 1 < l.size(); i += 2) {
                const int hi = digit(l[i]), lo = digit(l[i + 1]);
                if (hi < 0 || lo < 0) return true;
                form += static_cast<char>(hi * 16 + lo);
            }
            forms.emplace_back(std::strtoul(l.c_str() + 6, nullptr, 10), std::move(form));
            return true;
        });
        if (lines.size() < 4) return false;
        std::vector<Entry> history;
        for (size_t i = 3; i < lines.size() && history.size() < 1000; ++i) {
            const size_t space = lines[i].find(' ');
            if (space == std::string::npos) return false;
            history.push_back({lines[i].substr(space + 1), static_cast<float>(std::atol(lines[i].c_str()))});
        }
        const size_t index = static_cast<size_t>(std::strtoul(lines[2].c_str(), nullptr, 10));
        if (index >= history.size()) return false;
        for (auto& [which, form] : forms) if (which < history.size()) history[which].form = std::move(form);
        for (const auto& [which, far] : across) if (which < history.size()) history[which].across = far;
        const web::Url u = web::parseUrl(sourceOf(history[index].url));
        if (u.scheme != "http" && u.scheme != "https" && history[index].url != kNewTab) return false;   // (a web page, or a new tab's blank one)
        bounces_ = std::atoi(lines[1].c_str());
        replaced_.reset();
        if (const size_t a = lines[1].find(' '); a != std::string::npos)
            if (const size_t b = lines[1].find(' ', a + 1); b != std::string::npos)
                replaced_ = Entry{lines[1].substr(b + 1), static_cast<float>(std::atol(lines[1].c_str() + a))};
        history_ = std::move(history);
        index_ = index;
        return true;
    }

    // Going to `url` in a new process (for Mode::History it's history_[index_] already;
    // `bounced`: a redirect took us there). If none can be started, here, as before,
    // just without that site's cookies.
    void handOff(const std::string& url, Mode mode, bool bounced) {
        if (mode == Mode::New) (void)keepForm();
        std::vector<Entry> history = history_;
        size_t index = index_;
        if (mode == Mode::New) {
            if (index < history.size()) history[index].scroll = node_->scrollY(), history[index].across = node_->scrollX();
            if (index < history.size()) history.resize(index + 1), ++index;
            else index = 0, history.clear();
            history.push_back({url, 0});
        }
        handing_off_ = true;
        showAddress(url);
        XApplication::setTitle(fbx::xkit::tr("Loading..."));
        const uint64_t mine = ++generation_;   // what this process was loading stops
        const auto stay = [this, url, mode, mine] {
            if (!handing_off_ || generation_.load() != mine) return;
            handing_off_ = false;
            bounces_ = kMaxBounces;   // and no more trying: it would only come back here
            keep_bounces_ = true;
            navigate(url, mode, std::nullopt, true);
        };
        fbx::xkit::handOffBrowsing(state(history, index, bounced ? bounces_ + 1 : 0, mode == Mode::History ? replaced_ : std::nullopt), [stay](bool taken) {
            if (taken) std::_Exit(0);   // the new process has the window now
            stay();
        });
        // Nothing came of it (no shell to start it): carry on here.
        fbx::aside([stay] {
            std::this_thread::sleep_for(std::chrono::seconds(10));
            XApplication::post(stay);
        });
    }

    void pushHistory(const std::string& url) { pushHistory(url, node_->scrollY()); }
    void pushHistory(const std::string& url, float scroll) {   // (where this one is scrolled to)
        (void)keepForm();
        if (index_ < history_.size()) {
            history_[index_].scroll = scroll;
            history_[index_].across = node_->scrollX();
            history_.resize(index_ + 1);
            ++index_;
        } else {
            index_ = 0;
            history_.clear();
        }
        history_.push_back({url, 0});
        if (history_.size() > kMaxHistory) history_.erase(history_.begin()), --index_;
    }

    void travel(int delta) {
        const auto target = static_cast<long>(index_) + delta;
        if (target < 0 || target >= static_cast<long>(history_.size())) return;
        // (To another place of the page that's here, it isn't left.)
        if (const Entry& to = history_[static_cast<size_t>(target)]; (to.page == 0 || to.page != generation_.load()) && asksToStay([this, delta] { travel(delta); })) return;
        history_[index_].scroll = node_->scrollY();
        history_[index_].across = node_->scrollX();
        (void)keepForm();
        replaced_.reset();
        index_ = static_cast<size_t>(target);
        const Entry to = history_[index_];
        const std::shared_ptr<Page> page = node_->sharedPage();
        // Another place of the page that's here: it's told, and shows that itself.
        if (page && to.page != 0 && to.page == generation_.load()) {
            showAddress(to.url);
            if (keepable(to.url)) fbx::xkit::saveTabState(state(history_, index_, bounces_));
            const bool scroll_back = !page->script || page->script->traversed(to.at);
            pageChanged(page);
            node_->target(percentDecoded(web::parseUrl(to.url).fragment));
            // (Once what it shows there is laid out.)
            if (scroll_back)
                XApplication::post([this, to] {
                    if (generation_.load() == to.page && index_ < history_.size() && history_[index_].at == to.at) node_->scrollTo(to.scroll), node_->scrollAcross(to.across);
                });
            XApplication::requestFrame();
            return;
        }
        navigate(to.url, Mode::History);
    }

    // (`over_typing`: even over what's being typed in the field, as Esc does. Otherwise
    // that's kept, as Chromium keeps an edit: a page going on by itself mustn't take it.)
    // The title a page's script sets (a single-page site's next page): the window's, once
    // it's changed. (Read from the head's <title>, a few children in.)
    void followTitle() {
        if (!node_ || !node_->page()) return;
        std::string now = node_->title();
        if (now.empty() || now == shown_title_) return;
        shown_title_ = now;
        XApplication::setTitle(tabTitle());
    }

    // The page's address changed without loading (history.pushState/replaceState): a new
    // entry for Back (push) or this one's address. Only within its own origin, as browsers
    // allow it: a page can't make the field show another site.
    void sameDocument(const std::string& url, bool push, size_t entry, float scroll) {
        if (index_ >= history_.size() || url.size() >= fbx::xserver::fetch_policy::kWebMaxUrl) return;
        const std::string& at = history_[index_].url;
        if (url == at && !push) return;
        if (webOrigin(url) != webOrigin(at) || webOrigin(url) == "null") {
            std::fprintf(stderr, "[nav] an address of another origin dropped%s\n", told(url).c_str());
            return;
        }
        if (push) {
            pushHistory(url, scroll);
            history_[index_].page = generation_.load();
            history_[index_].at = entry;
        } else {
            // (Its place then: Back may have been pressed since.)
            const auto its = std::ranges::find_if(history_, [&](const Entry& e) { return e.page == generation_.load() && e.at == entry; });
            if (its == history_.end()) return;
            its->url = url;
            if (its != history_.begin() + static_cast<long>(index_)) return;
        }
        showAddress(url);
        if (on_library) on_library();   // (Back's state, the tab's address)
        if (keepable(url)) fbx::xkit::saveTabState(state(history_, index_, bounces_));
    }

    void showAddress(const std::string& url, bool over_typing = false) {
        const bool typing = !over_typing && holdForTyping();
        address_shown_ = url == kNewTab ? std::string{} : url;
        if (typing) {
            if (on_library) on_library();
            return;
        }
        if (address_) {
            address_->setText(address_shown_);
            // In the field, not typed in yet (Alt+D, a click): still all chosen, so what's
            // typed next replaces it. (A redirect just after Alt+D put the caret at the end,
            // and the address typed was added to the new one.)
            const auto focused = XApplication::getFocusedElement();
            if (focused && focused->sourceWidget() == address_) address_->selectAll();
        }
        hideSuggestions();
        if (on_library) on_library();   // (the star: whether this one's kept)
    }

    void scrollToFragment(const std::string& fragment) {
        // Layout has to have seen the page: next frame.
        pending_fragment_ = fragment;
        XApplication::post([this] {
            const std::string name = percentDecoded(pending_fragment_);
            node_->target(name);
            if (const auto top = node_->anchorTop(name)) node_->scrollTo(*top);
        });
    }

    // A form's request is the next page.
    // `here`: in this process whatever the site (a new one couldn't be started).
    // The page that's shown asks not to be left without a word (its "beforeunload", once whoever's
    // at it has done something there): they're asked, with words of ours, and `go` is what
    // leaves it, or nothing does. True: asked (or being asked already), `go` not done yet.
    bool asksToStay(std::function<void()> go) {
        if (leaving_ok_) return false;
        if (leaving_asked_) return true;                // (one question at a time: this going is dropped)
        const std::shared_ptr<Page> page = node_ ? node_->sharedPage() : nullptr;
        if (!page || !page->script || page->shown_as != generation_.load() || !page->script->asksBeforeLeaving()) return false;
        (void)dirtied(page);
        leaving_asked_ = true;
        std::fprintf(stderr, "[nav] the page asks before it's left\n");
        Dialog::confirm("Leave this page?", "What you entered on it may not be saved.", "Leave",
                        [this, go = std::move(go), mine = generation_.load()] {
                            leaving_asked_ = false;
                            if (generation_.load() != mine) return;      // (gone meanwhile by itself)
                            leaving_ok_ = true;
                            go();
                            leaving_ok_ = false;
                        },
                        [this] {
                            leaving_asked_ = false;
                            if (index_ < history_.size()) showAddress(history_[index_].url);   // (not the one typed)
                        });
        return true;
    }
    bool leaving_asked_ = false, leaving_ok_ = false;

    // The desktop closes tabs, without a word from their process: one whose page may ask to
    // stay says so beforehand, and is then asked (closeAsked).
    void sayIfMayAsk() {
        const std::shared_ptr<Page> page = node_ ? node_->sharedPage() : nullptr;
        const bool may = !can_close_ && page && page->script && page->shown_as == generation_.load() && page->script->mayAskBeforeLeaving();
        if (may == may_ask_told_) return;
        may_ask_told_ = may;
        XApplication::tellTabClosing(may ? fbx::shared::TabClosing::MayAsk : fbx::shared::TabClosing::WontAsk);
    }
public:
    void closeAsked(bool window) {
        const auto close = [this, window] {
            // (Its window may stay for another tab's sake: this one isn't asked again till
            // it's in front again.)
            can_close_ = true;
            may_ask_told_ = false;
            XApplication::tellTabClosing(fbx::shared::TabClosing::Close, window);
        };
        // (Its page has a box of its own up: that's no reason to stay.)
        if (!leaving_asked_ && (Dialog::isOpen() || !asksToStay(close))) return close();
        XApplication::tellTabClosing(fbx::shared::TabClosing::Asking);
    }
    // The window's only tab, closed by this process itself.
    void closeOnly() {
        if (!asksToStay([] { std::_Exit(0); })) std::_Exit(0);
    }

private:
    bool may_ask_told_ = false, can_close_ = false;

    void navigate(const std::string& url, Mode mode, std::optional<web::FormSubmission> post = std::nullopt, bool here = false) {
        if (asksToStay([this, url, mode, post, here] { navigate(url, mode, post, here); })) return;
        if (!here && !post && otherSite(url)) {
            handOff(url, mode, false);
            return;
        }
        waits_ = false;
        if (keep_bounces_) keep_bounces_ = false;
        else bounces_ = 0;   // somewhere the user went, not a redirect
        const bool source = url.starts_with(kViewSource);
        if (site_url_.empty() && keepable(sourceOf(url))) site_url_ = sourceOf(url);
        // Whether a redirect to another site goes on to a new process (decided now: the
        // load runs on another thread).
        const std::string site_url = site_url_;
        const bool may_bounce = !site_url.empty() && bounces_ < kMaxBounces && !std::getenv("XWEB_NO_HANDOFF") && XApplication::getBus();
        if (mode == Mode::New) replaced_.reset(), pushHistory(url);
        showAddress(url);
        XApplication::setTitle(fbx::xkit::tr("Loading..."));
        const uint64_t mine = ++generation_;
        web::js::forgetParsed();   // the last page's, never run
        load_started_ = std::chrono::steady_clock::now();
        const float restore = mode == Mode::History ? history_[index_].scroll : (mode == Mode::Reload ? node_->scrollY() : 0);
        across_to_restore_ = mode == Mode::History ? history_[index_].across : mode == Mode::Reload ? node_->scrollX() : 0;
        form_for_ = mine;
        form_to_restore_ = mode == Mode::History && index_ < history_.size() ? history_[index_].form : std::string();
        form_again_at_.reset();
        std::optional<std::string> built_in;
        if (url == kNewTab) {
            const Color c = newTabGround();
            char css[64];
            std::snprintf(css, sizeof(css), "rgb(%d,%d,%d)", static_cast<int>(c.r * 255 + 0.5f), static_cast<int>(c.g * 255 + 0.5f), static_cast<int>(c.b * 255 + 0.5f));
            built_in = "<!doctype html><title>" + fbx::xkit::tr("New tab") + std::string("</title><body style='margin:0;height:100vh;background:") + css + "'>";
        }
        fbx::aside([this, url, source, mine, mode, restore, post = std::move(post), site_url, may_bounce, built_in = std::move(built_in)] {
            // XWEB_DEBUG_PERF: how long each step of the load took.
            static const bool perf = std::getenv("XWEB_DEBUG_PERF") != nullptr;
            const auto t0 = std::chrono::steady_clock::now();
            const auto mark = [&](const char* what) {
                if (perf) std::fprintf(stderr, "[perf] load %s at %.0f ms\n", what,
                                       std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            };
            auto page = std::make_shared<Page>();
            Resource got;
            if (built_in) {
                got.ok = true;
                got.body = *built_in;
                got.content_type = "text/html";
                got.final_url = url;
            } else {
                got = post ? loadPost(*post) : load(sourceOf(url), true, {}, true);
            }
            mark("page fetched");
            if (generation_.load() != mine) return;
            if (got.download) {   // a file to keep: downloaded, and the page stays
                XApplication::post([this, mine, mode, got] {
                    if (generation_.load() == mine) downloadInstead(got, mode == Mode::New);
                });
                return;
            }
            // Sent on to another site: what it answered came without its cookies, so
            // it's loaded again in a process of its own.
            if (got.ok && !post && may_bounce && !got.final_url.empty() && !web::sameSite(site_url, got.final_url)) {
                const web::Url f = web::parseUrl(got.final_url);
                if (f.scheme == "http" || f.scheme == "https") {
                    XApplication::post([this, mine, final_url = (source ? std::string(kViewSource) : std::string{}) + got.final_url] {
                        if (generation_.load() != mine) return;
                        if (index_ < history_.size()) history_[index_].url = final_url;
                        handOff(final_url, Mode::History, true);
                    });
                    return;
                }
            }
            page->url = !got.ok ? url : source ? std::string(kViewSource) + got.final_url : got.final_url;
            if (got.ok) page->charset = web::detectCharset(got.body, got.content_type);
            // (A source is text, all of it escaped: nothing in it runs or is fetched.)
            page->doc = web::parseHtml(source && got.ok ? sourceHtml(got, page->url) : htmlFor(got, url), web::ParseOptions{.scripting = true});
            page->base = findBase(*page->doc, page->url);
            mark("parsed");
            // Its scripts are fetched while it's shown: it can be looked at once its
            // stylesheets are here (bbc.com: 0.2 s, its scripts 1 s), and they run after
            // that, as they come. (Modules are all waited for. Only this thread fills
            // page->scripts; nothing else reads them until they run.)
            //
            // Fetched once the stylesheets are here, though: the page is shown only then,
            // and its scripts run only after that, so fetching (and parsing) them alongside
            // just slowed the stylesheets (theverge.com's shown at 1.35 s, 0.42 s without).
            // Not waited for long, a stylesheet's server being slow (XWEB_SCRIPTS_WITH_SHEETS=1:
            // all together, as before).
            std::mutex sheets_mutex;
            std::condition_variable sheets_cv;
            bool sheets_in = false;
            const auto fetch_scripts = [&](bool wait) {
                static const bool together = std::getenv("XWEB_SCRIPTS_WITH_SHEETS") != nullptr;
                if (wait && !together) {
                    std::unique_lock lock(sheets_mutex);
                    sheets_cv.wait_for(lock, kScriptsAfterSheets, [&] { return sheets_in; });
                }
                loadScripts(*page, generation_, mine);
                mark("scripts fetched");
            };
            // (No thread to be had just then: the scripts after the stylesheets, on this one.)
            std::thread scripts;
            try { scripts = std::thread(fetch_scripts, true); } catch (const std::system_error&) {}
            loadSheets(*page, generation_, mine);
            {
                std::lock_guard lock(sheets_mutex);
                sheets_in = true;
            }
            sheets_cv.notify_all();
            mark("stylesheets fetched");
            if (generation_.load() == mine) {
                std::vector<std::string> images = imageSources(*page);
                XApplication::post([this, page, mine, restore, images = std::move(images), t0]() mutable {
                    whenNotTyping([this, page, mine, restore, images = std::move(images), t0]() mutable {
                    if (generation_.load() != mine) return;
                    install(page, restore);
                    if (perf) std::fprintf(stderr, "[perf] load shown at %.0f ms\n",
                                           std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
                    loadImages(page, std::move(images), mine);
                    });
                });
            }
            if (scripts.joinable()) scripts.join();
            else fetch_scripts(false);
            if (generation_.load() != mine) return;
            XApplication::post([this, page, mine] {
                whenNotTyping([this, page, mine] {   // (after it's shown: in order)
                    if (generation_.load() != mine || node_->page() != page.get()) return;
                    scripts_pending_ = page;
                    scripts_wait_frames_ = 1;   // after it's been painted as it came
                });
            });
        });
    }

public:
    // Ctrl+C or X on a page, or the menu's: `text` (as `html`) to the clipboard, unless the page says
    // itself what is. True: it went as usual (what's cut may go).
    bool copyFrom(Page* page, const web::Node* target, bool cut, const std::string& text, const std::string& html = {}) {
        std::optional<web::PageScript::Clip> own;
        if (page && page->script && page->doc) {
            own = page->script->copying(const_cast<web::Node*>(target ? target : page->doc->body()), cut);
            if (dirtied(page)) { if (page == node_->page()) node_->scriptChanged(); else node_->frameChanged(); }
        }
        auto* bus = XApplication::getBus();
        if (own) {
            if (bus && !(own->text.empty() && own->html.empty())) toClipboard(*bus, own->text, own->html);
            return false;
        }
        if (bus && !text.empty()) toClipboard(*bus, text, html);
        return true;
    }

private:

    static std::string sourceHtml(const Resource& got, const std::string& url) {
        return "<!doctype html><title>" + escapeHtml(url) + "</title><body style='margin:8px;background:#fff;color:#000'>"
               "<pre style='margin:0;font-size:13px;white-space:pre-wrap;overflow-wrap:anywhere'>\n" + escapeHtml(web::decodeToUtf8(got.body, got.content_type)) + "</pre>";
    }

    // What to show for what we got.
    static std::string htmlFor(const Resource& got, const std::string& url) {
        if (!got.ok) return message(got.error, url);
        const std::string& type = got.content_type;
        if (type.starts_with("image/")) return "<!doctype html><title>" + escapeHtml(url) + "</title><body style='margin:0;background:#222'><img src=\"" + escapeHtml(got.final_url) + "\">";
        if (type.starts_with("text/plain")) return "<!doctype html><title>" + escapeHtml(url) + "</title><pre>" + escapeHtml(web::decodeToUtf8(got.body, type)) + "</pre>";
        if (type.empty() || type.starts_with("text/") || type.find("html") != std::string::npos || type.find("xml") != std::string::npos)
            return web::decodeToUtf8(got.body, type);
        return message(fbx::xkit::trf("This is a {0} file, which can't be shown here.", {type}), url);
    }

    static std::string message(const std::string& text, const std::string& url) {
        return "<!doctype html><title>" + escapeHtml(fbx::xkit::tr("Can't open this page")) + "</title><style>body{font-family:sans-serif;margin:64px;color:#333}"
               "h1{font-size:24px;font-weight:600}p{color:#666;word-break:break-all}</style><h1>" + escapeHtml(fbx::xkit::tr(text)) + "</h1><p>" + escapeHtml(url) + "</p>";
    }

    void install(const std::shared_ptr<Page>& page, float scroll) {
        node_->show(page);
        replaced_.reset();
        // Its scripts run once they've all come and it's been painted as it came (see
        // navigate): there's the page to look at meanwhile, not a blank one.
        scripts_pending_.reset();
        // Redirected? This is where we are now.
        if (index_ < history_.size()) {
            history_[index_].url = page->url;
            history_[index_].page = generation_.load();
            history_[index_].at = 0;
        }
        page->shown_at = std::chrono::steady_clock::now();
        page->shown_as = generation_.load();
        // Come back to (Back, a tab opened again, a session restored): what was typed into its
        // fields is there again, where the page is still as it was; and once more in a moment,
        // for the fields its scripts make.
        if (form_for_ == generation_.load() && !form_to_restore_.empty() && page->doc) {
            web::restoreFormSnapshot(page->doc->root(), page->forms, form_to_restore_);
            if (index_ < history_.size()) history_[index_].form = std::move(form_to_restore_);
            form_again_at_ = page->shown_at + std::chrono::milliseconds(1500);
            XApplication::wakeIn(1500);
        }
        form_to_restore_.clear();
        form_seen_ = form_changing_ = page->forms.version;
        cameraFollowsPage();
        showAddress(page->url);
        node_->scrollTo(scroll);
        node_->putAcross(across_to_restore_);
        const web::Url url = web::parseUrl(page->url);
        if (url.has_fragment && scroll == 0) scrollToFragment(url.fragment);
        else if (url.has_fragment) XApplication::post([this, name = percentDecoded(url.fragment)] { node_->target(name); });
        XApplication::post([this, url = page->url] {
            // The title comes out of layout, which has just run.
            XApplication::setTitle(tabTitle());
            if (keepable(url)) fbx::xkit::webdata::visited(url, node_->title());   // (into History)
        });
        // Kept by the compositor: for Ctrl+Shift+T once it's closed, and the next start.
        // (A web page or a new tab's: a file, or a page made here, can't be opened again so.)
        if (keepable(page->url) || page->url == kNewTab) fbx::xkit::saveTabState(state(history_, index_, bounces_));
    }

    // What a script has changed, laid out and drawn: it asks where the text is.
    void freshForScript(Page* page) {
        if (page->script && dirtied(page)) node_->scriptChanged();
        const bool changed = node_->takeUnasked();
        if (changed || node_->layoutStale() || node_->stale()) node_->refreshForScript();
        node_->paintForScript();
    }

    // A script moved the keyboard: the page hears of it, as when the user does. (Two that give
    // it to each other, for ever, are stopped.)
    static void tellFocus(Page& page, web::Node* from, web::Node* to) {
        static int deep = 0;
        if (!page.script || deep >= 8) return;
        ++deep;
        page.script->focusMoved(from, to);
        --deep;
    }

    // The page's scripts run once it's shown, in its own world; what they ask of the
    // browser goes through these.
    // A frame's (`frame`: its <iframe> in the page shown) run in a world of their own too,
    // by way of what of this a frame's can have (not the page's geometry, nor its media).
    void startScripts(const std::shared_ptr<Page>& page, const web::Node* frame = nullptr) {
        web::PageScript::Host host;
        host.url = page->url;
        host.base = page->base;
        std::tie(host.viewport_w, host.viewport_h) = pageViewport();
        if (frame) {
            if (const std::string* name = frame->attr("name")) host.window_name = *name;
            const auto [fw, fh] = node_->frameSize(frame);
            host.viewport_w = fw > 0 ? fw : 300;
            host.viewport_h = fh > 0 ? fh : 150;
            // Loaded from the page it's in (the Referer its request was sent with).
            if (std::shared_ptr<Page> parent = node_->parentOf(page.get())) {
                host.referrer = referrerFor(parent->url, page->url);
                for (std::shared_ptr<Page> up = parent; up && host.ancestor_origins.size() < 8; up = node_->parentOf(up.get()))
                    host.ancestor_origins.push_back(webOrigin(up->url));
            }
        }
        host.forms = &page->forms;
        host.breathe = [] { XApplication::breathe(); };
        host.collecting = [] { XApplication::showNext(); };
        if (!frame && XApplication::isFullscreen()) XApplication::setFullscreen(false);   // (it was the last page's)
        if (!frame) let_go_ = false;
        if (!frame && XApplication::isPointerHeld()) XApplication::holdPointer(false);
        // The pointer held: as the whole screen, but a page that let go of it itself may
        // have it again without a click.
        host.pointer_lock = [this, weak = std::weak_ptr<Page>(page), sandbox = frame ? frame->attr("sandbox") : nullptr](bool on) {
            if (!on) {
                let_go_ = true;
                XApplication::post([] { XApplication::holdPointer(false); });
                return true;
            }
            if (hidden_ || !pointer_page_.expired() || (sandbox && sandbox->find("allow-pointer-lock") == std::string::npos)) return false;
            if (!let_go_ && std::chrono::steady_clock::now() - g_last_activation > std::chrono::seconds(5)) return false;
            let_go_ = false;
            pointer_page_ = weak;
            XApplication::post([] { XApplication::holdPointer(true); });
            return true;
        };
        // The whole screen, for something on the page: only just after a click or a key, and
        // from a frame only when the page it's in lets it. (Esc always leaves: setOnShortcut.)
        host.full_screen = [this, weak = std::weak_ptr<Page>(page)](bool on) {
            if (!on) {
                XApplication::post([] { XApplication::setFullscreen(false); });
                return true;
            }
            if (hidden_ || std::chrono::steady_clock::now() - g_last_activation > std::chrono::seconds(5)) return false;
            std::vector<std::pair<std::weak_ptr<Page>, const web::Node*>> frames;   // (outermost last)
            for (std::shared_ptr<Page> p = weak.lock(); p && p.get() != node_->page();) {
                const web::Node* iframe = node_->frameOf(p.get());
                const std::string* allow = iframe ? iframe->attr("allow") : nullptr;
                if (!iframe || (!iframe->attr("allowfullscreen") && !(allow && allow->find("fullscreen") != std::string::npos))) return false;
                p = node_->parentOf(p.get());
                if (!p || frames.size() > 8) return false;
                frames.emplace_back(p, iframe);
            }
            XApplication::post([this, frames = std::move(frames)] {
                for (const auto& [in, iframe] : frames)
                    if (const std::shared_ptr<Page> p = in.lock(); p && p->script) p->script->frameFullScreen(const_cast<web::Node*>(iframe));
                if (XApplication::isFullscreen()) fullScreenChanged(true);
                else XApplication::setFullscreen(true);
            });
            return true;
        };
        host.wake = [] { XApplication::post([] {}); };
        host.console = consoleTo("page");
        // (Not once something else is being gone to: a page's own redirect, its script's
        // timer, mustn't take over the address the user has just typed, nor a link clicked.)
        host.navigate = [this, mine = generation_.load()](const std::string& url) {
            if (url.starts_with(kViewSource)) return;   // (the user's only, as in Chromium)
            XApplication::post([this, url, mine] {
                if (generation_.load() == mine) navigate(url, Mode::New);
                else std::fprintf(stderr, "[nav] a page's own going elsewhere dropped, as another was gone to%s\n", told(url).c_str());
            });
        };
        // Its address changed without loading (history.pushState): the field, the title and
        // Back follow. (A frame's is its own; it's set to nothing below for those.)
        host.address_changed = [this, mine = generation_.load()](const std::string& url, bool push, size_t entry) {
            // (Scrolled as it is now: what comes next is often a scrollTo(0, 0).)
            XApplication::post([this, url, push, entry, mine, scroll = node_->scrollY()] {
                if (generation_.load() == mine) sameDocument(url, push, entry, scroll);
            });
        };
        host.history_before = index_;
        host.history_length = history_.size();
        host.travel = [this, mine = generation_.load()](int by) {
            XApplication::post([this, by, mine] {
                if (generation_.load() != mine) return;
                if (by) travel(by);
                else reload();
            });
        };
        // The next page in this one's place: asked for, or gone to as it loads with nobody
        // having touched it (Back would only bounce off it).
        host.navigate_instead = [this, weak = std::weak_ptr<Page>(page), mine = generation_.load()](const std::string& url, bool asked) {
            if (url.starts_with(kViewSource)) return;   // (the user's only, as in Chromium)
            XApplication::post([this, url, asked, weak, mine] {
                if (generation_.load() != mine) return;
                const std::shared_ptr<Page> from = weak.lock();
                if (index_ < history_.size() && (asked || (from && g_last_activation < from->shown_at))) {
                    replaceEntry(url);
                } else {
                    navigate(url, Mode::New);
                }
            });
        };
        host.to_fragment = [this, mine = generation_.load()](const std::string& fragment) {
            XApplication::post([this, fragment, mine] {
                if (generation_.load() == mine) scrollToFragment(fragment);
            });
        };
        // A page's window.open: a tab, but only just after a click (pop-ups not asked for
        // are blocked, as every browser does).
        host.open_window = [this](const std::string& url) {
            if (std::chrono::steady_clock::now() - g_last_activation > std::chrono::seconds(1)) return;
            g_last_activation = {};   // (one a click)
            XApplication::post([this, url] { openInTab(url); });
        };
        host.rect = [this, raw = page.get()](const web::Node* n) -> std::optional<web::ElementRect> {
            // Laid out again once per change, not per question: a script asking for many
            // boxes or styles in one turn mustn't redo the whole page each time.
            if (raw->script && raw->script->inFrame(n)) {
                const std::shared_ptr<Page> in = node_->liveFrameFor(*raw, n);
                return in ? node_->frameRectOf(in.get(), n) : std::nullopt;
            }
            if (raw->script && dirtied(raw)) node_->scriptChanged();
            const bool changed = node_->takeUnasked();
            if (changed || node_->layoutStale() || node_->stale()) node_->refreshForScript();
            if (const web::ElementBox* b = node_->boxOf(n)) {
                const web::Shift by = node_->pinShift(b->pin);
                return web::ElementRect{b->x + by.x, b->y + by.y, b->w, b->h, b->lx + by.x, b->ly + by.y, b->lw, b->lh};
            }
            return std::nullopt;
        };
        // (The page drawn is laid out again at each frame it's changed by then.)
        host.rect_as_laid_out = [this, raw = page.get()](const web::Node* n) -> std::optional<web::ElementRect> {
            if (raw->script && raw->script->inFrame(n)) {
                const std::shared_ptr<Page> in = node_->liveFrameFor(*raw, n);
                return in ? node_->frameRectOf(in.get(), n) : std::nullopt;
            }
            if (node_->page() != raw) return std::nullopt;
            if (const web::ElementBox* b = node_->boxOf(n)) {
                const web::Shift by = node_->pinShift(b->pin);
                return web::ElementRect{b->x + by.x, b->y + by.y, b->w, b->h, b->lx + by.x, b->ly + by.y, b->lw, b->lh};
            }
            return std::nullopt;
        };
        host.clip_as_laid_out = [this, raw = page.get()](const web::Node* n, const web::Node* root) -> std::optional<web::ElementRect> {
            if (node_->page() != raw || !raw->script || raw->script->inFrame(n)) return std::nullopt;
            return node_->clipOf(n, root);
        };
        host.text_rects = [this, raw = page.get()](const web::Node* n) {
            if (raw->script && raw->script->inFrame(n)) {
                const std::shared_ptr<Page> in = node_->liveFrameFor(*raw, n);
                return in ? node_->frameTextRectsOf(in.get(), n) : std::vector<web::ElementRect>{};
            }
            freshForScript(raw);
            return node_->textRectsOf(n);
        };
        host.page_selection = [this, raw = page.get()]() -> std::optional<web::PageScript::Host::PageSelection> {
            if (!node_->selectionIsFor(raw)) return std::nullopt;
            if (node_->selectionAway()) node_->freshFrames();
            return node_->pageSelection();
        };
        host.copy_text = [raw = page.get()](const std::string& text, const std::string& html) {
            if (!raw->activated || std::chrono::steady_clock::now() - g_last_activation > std::chrono::seconds(5)) return false;
            auto* bus = XApplication::getBus();
            if (bus) toClipboard(*bus, text, html);
            return bus != nullptr;
        };
        host.select_page = [this, raw = page.get()](const web::Node* root, const web::PageScript::Host::PageSelection* s) {
            if (node_->page() != raw) return;
            if (s && raw->script->inFrame(root)) (void)node_->liveFrameFor(*raw, root);
            else if (s) freshForScript(raw);
            node_->selectPage(root, s);
        };
        host.computed_style = [this, raw = page.get()](const web::Node* n) -> std::shared_ptr<const std::unordered_map<std::string, std::string>> {
            if (raw->script && raw->script->inFrame(n)) {
                const std::shared_ptr<Page> in = node_->liveFrameFor(*raw, n);
                return in ? node_->frameComputedStyle(in.get(), n) : nullptr;
            }
            // Styled again, not laid out: styles are all it asks about.
            if (raw->script && dirtied(raw)) node_->scriptChanged();
            const bool changed = node_->takeUnasked();
            if (changed || node_->stale()) node_->restyleForScript();
            return node_->computedStyleShared(n);
        };
        host.computed_value = [this, raw = page.get()](const web::Node* n, const std::string& name) -> std::optional<std::string> {
            if (raw->script && raw->script->inFrame(n)) {
                const std::shared_ptr<Page> in = node_->liveFrameFor(*raw, n);
                return in ? node_->frameComputedValue(in.get(), n, name) : std::nullopt;
            }
            if (raw->script && dirtied(raw)) node_->scriptChanged();
            const bool changed = node_->takeUnasked();
            return node_->computedValueForScript(n, name, changed);
        };
        Page* raw = page.get();
        host.activate = [this](const web::Node* n) { activateNode(n); };
        host.load_image = [this, page_weak = std::weak_ptr<Page>(page)](const std::string& url, bool cors) {
            if (std::shared_ptr<Page> p = page_weak.lock()) {
                p->images_asked.insert(url);
                // Fetched from now, while the script runs on (Daum's goes on for seconds).
                if (!cors && p->script) loadImages(p, {url}, generation_.load(), /*from_script=*/true);
            }
            XApplication::post([this, page_weak, url, cors] {
                std::shared_ptr<Page> p = page_weak.lock();
                if (!p) return;
                if (const auto it = p->images_asked.find(url); it != p->images_asked.end()) p->images_asked.erase(it);
                if (!p->script) return;
                // To be read, and it was got without asking if it may be: got again.
                if (cors && !sameOrigin(p->url, url) && p->cors_images.insert(url).second) {
                    p->requested.erase(url);
                    p->failed_images.erase(url);
                    loadImages(p, {url}, generation_.load());
                    return;
                }
                // Here or given up on already: say so now (the loader won't again).
                if (p->images.count(url) || p->failed_images.count(url)) {
                    p->script->imageLoaded(url, p->images.count(url) > 0);
                    if (dirtied(p)) node_->scriptChanged();
                    return;
                }
                loadImages(p, {url}, generation_.load());
            });
        };
        host.canvas_text = [](const std::string& text, const std::string& font, float scale, bool render) {
            return canvasText(text, font, scale, render);
        };
        // A loaded image's pixels for a canvas: an SVG drawn at its own size.
        host.image_pixels = [this, raw](const std::string& url) -> std::shared_ptr<const web::Raster> {
            Page* p = raw;   // (the page owns its script: it outlives this)
            const auto find = [](const Page* in, const std::string& key) -> LoadedImage* {
                const auto it = in->images.find(key);
                return it == in->images.end() ? nullptr : it->second.get();
            };
            // (Mostly said whole, as currentSrc is: worked out only if it isn't one's name.)
            LoadedImage* found = find(p, url);
            if (!found) {
                const std::string key = web::resolveUrl(p->base, url);
                found = find(p, key);
                // (A frame's videos' pictures are kept with the page it's in.)
                if (!found)
                    if (const Page* top = node_->picturesOf(p); top != p) found = find(top, key);
            }
            if (!found) return nullptr;
            LoadedImage& img = *found;
            if (!img.svg) return img.shared();
            auto r = std::make_shared<web::Raster>();
            const web::SvgSize& z = img.svg->size();
            *r = img.svg->render(static_cast<uint32_t>(z.width.value_or(300)), static_cast<uint32_t>(z.height.value_or(150)), &svgTexts());
            r->tainted = !img.readable;
            return r;
        };
        host.decode_image = [](const std::string& bytes, const std::string& type) -> std::shared_ptr<const web::Raster> {
            const std::string ext = type.find("jpeg") != std::string::npos ? "jpg" : type.find("webp") != std::string::npos ? "webp"
                                  : type.find("gif") != std::string::npos ? "gif" : type.find("avif") != std::string::npos ? "avif" : "png";
            auto image = decodeImage("file:///picture." + ext, bytes, type);
            if (!image) return nullptr;
            auto r = std::make_shared<web::Raster>();
            if (image->svg) {
                const web::SvgSize& z = image->svg->size();
                *r = image->svg->render(static_cast<uint32_t>(z.width.value_or(300)), static_cast<uint32_t>(z.height.value_or(150)), &svgTexts());
            } else {
                r->width = image->width;
                r->height = image->height;
                r->rgba = std::move(image->pixels);
            }
            return r;
        };
        host.element_at = [this](float x, float y) -> web::Node* {
            web::Node* n = node_->nodeAt(x, y);
            while (n && !n->isElement()) n = n->parent;
            return n;
        };
        host.sheet_state = [page = page.get()](const std::string& url) -> std::optional<bool> {
            const auto it = page->sheets.find(url);
            if (it == page->sheets.end()) return std::nullopt;
            return true;   // (one that failed is kept empty: a stylesheet with nothing in it)
        };
        host.sheet_text = [page = page.get()](const std::string& url) -> std::optional<std::string> {
            const auto it = page->sheets.find(url);
            if (it == page->sheets.end()) return std::nullopt;
            return it->second;
        };
        host.image_pending = [page = page.get()](const std::string& url) {
            return page->images_asked.count(url) || (page->requested.count(url) && !page->images.count(url) && !page->failed_images.count(url));
        };
        host.script_coming = [page = page.get()](const std::string& url) { return page->coming_scripts.count(url) > 0; };
        host.image_state = [page = page.get()](const std::string& url) {
            web::PageScript::Host::ImageState st;
            if (const auto it = page->images.find(url); it != page->images.end()) {
                st.done = st.ok = true;
                if (it->second->svg) {
                    const web::SvgSize& z = it->second->svg->size();
                    st.width = static_cast<uint32_t>(z.width.value_or(300));
                    st.height = static_cast<uint32_t>(z.height.value_or(150));
                } else {
                    st.width = it->second->width;
                    st.height = it->second->height;
                }
            } else if (page->failed_images.count(url)) {
                st.done = true;
            }
            if (std::getenv("XWEB_DEBUG_IMAGES")) std::fprintf(stderr, "[image] asked of %s: %s\n", url.c_str(), st.done ? (st.ok ? "here" : "failed") : "coming");
            return st;
        };
        host.submit = [this, raw](const web::Node* form, const web::Node* by) {
            if (auto sub = web::submitForm(form, by, raw->forms, raw->base, raw->charset)) submitAt(*raw, form, by, std::move(*sub), false);
        };
        host.focus = [this, raw](const web::Node* n) {
            if (!web::isFocusable(n) || raw->forms.focused == n) return;
            // (Out of a frame, if that had it.)
            if (const Page* has = node_->keysPage(); has != raw && has && !has->live_in && node_->page() == raw && on_keys_to) on_keys_to(nullptr);
            auto* from = const_cast<web::Node*>(raw->forms.focused);
            raw->forms.moveTo(n);
            if (on_field) on_field();
            // (The ring, when it was a key that led to it: a menu opened by Enter.)
            const bool editable = web::editingHost(n) == n && web::controlKind(n) == web::ControlKind::None;
            const bool ring = g_keys_last && !editable && !web::isTypedInto(web::controlKind(n)) && node_->page() == raw;
            node_->setRing(ring ? node_->sharedPage() : nullptr, ring ? n : nullptr);
            node_->invalidate();
            if (editable) {   // (its caret: at its start, if it has none yet)
                if (raw->script && raw->script->inFrame(n)) (void)node_->liveFrameFor(*raw, n);
                else freshForScript(raw);
                if (node_->selectionHost() != n) {
                    const std::shared_ptr<Page> in = node_->frameOwning(n);
                    node_->caretAtStart(n, in ? node_->frameOf(in.get()) : nullptr);
                }
            }
            tellFocus(*raw, from, const_cast<web::Node*>(n));
        };
        // A form that isn't sent for what's in a field: which, and why.
        host.refused = [this, raw, focus = host.focus](const web::Node* n, const std::string& why) {
            focus(n);
            node_->reveal(raw, n);
            if (!why.empty()) Toast::show(why, 4000);
        };
        host.blur = [this, raw](const web::Node* n) {
            if (!n || raw->forms.focused != n) return;
            raw->forms.moveTo(nullptr);
            if (on_field) on_field();
            node_->setRing(nullptr, nullptr);
            node_->invalidate();
            tellFocus(*raw, const_cast<web::Node*>(n), nullptr);
        };
        host.scroll_to = [this](float x, float y) { node_->scrollPageByScript(x, y); };
        host.scroll_x = [this] { return node_->scrollX(); };
        host.reach = [this] { return node_->reach(); };
        host.scroll_y = [this] { return node_->scrollY(); };
        host.scrolled_box = [this, raw = page.get()](const web::Node* n) -> std::optional<web::PageScript::Host::ScrolledBox> {
            if (node_->page() != raw || !raw->script) return std::nullopt;
            if (raw->script->inFrame(n)) (void)node_->liveFrameFor(*raw, n);
            else freshForScript(raw);
            return node_->scrolledFor(n);
        };
        host.scroll_box = [this, raw = page.get()](const web::Node* n, float left, float top, bool smooth) {
            if (node_->page() != raw || !raw->script) return;
            if (raw->script->inFrame(n)) (void)node_->liveFrameFor(*raw, n);
            else freshForScript(raw);
            node_->scrollByScript(n, left, top, smooth);
        };
        // import() and anything else not fetched ahead: off the UI thread, back on it.
        std::weak_ptr<Page> weak = page;
        const std::string page_url = page->url, page_charset = page->charset;
        host.fetch_script = [this, weak, page_url, page_charset](const std::string& url, const std::string& charset, bool module,
                                                                  std::function<void(std::optional<std::string>)> done) {
            // One of the page's own: coming already.
            if (const std::shared_ptr<Page> p = weak.lock(); p && !module)
                if (const auto it = p->coming_scripts.find(url); it != p->coming_scripts.end()) {
                    fbx::aside([this, weak, url, done = std::move(done), coming = it->second] {
                        std::optional<std::string> body = coming.get();
                        XApplication::post([this, weak, url, done, body = std::move(body)] {
                            std::shared_ptr<Page> p = weak.lock();
                            if (!p || !p->script) return;   // the page is gone
                            if (body) p->scripts[url] = *body;
                            p->coming_scripts.erase(url);
                            done(body);
                            if (dirtied(p)) node_->scriptChanged();
                        });
                    });
                    return;
                }
            fbx::aside([this, weak, page_url, page_charset, url, charset, module, done = std::move(done)] {
                Resource got = load(url, web::sameSite(page_url, url), referrerFor(page_url, url));
                std::optional<std::string> body;
                // Not saying: as the script element says (jQuery's scriptCharset: Nate's
                // EUC-KR boxes), else as the page is.
                std::string type = got.content_type;
                if (web::detectCharset({}, type).empty()) {
                    const std::string& cs = !charset.empty() ? charset : page_charset;
                    type = "text/javascript; charset=" + (cs.empty() ? std::string("utf-8") : cs);
                }
                if (got.ok && got.http_status < 400 && got.body.size() <= (16u << 20)) body = web::decodeToUtf8(got.body, type);
                if (body) web::js::parseAhead(*body, module);   // here, not on the UI thread
                // XWEB_DEBUG_SCRIPTS=1: what each script fetch came to.
                if (std::getenv("XWEB_DEBUG_SCRIPTS"))
                    std::fprintf(stderr, "[script] %s: %s status %d, %zu bytes\n", url.c_str(), body ? "ok" : "FAILED", got.http_status, got.body.size());
                XApplication::post([this, weak, url, done, body = std::move(body)] {
                    std::shared_ptr<Page> p = weak.lock();
                    if (!p || !p->script) return;   // the page is gone
                    if (body) p->scripts[url] = *body;
                    done(body);
                    if (dirtied(p)) node_->scriptChanged();
                });
            });
        };
        // document.cookie: the browser's cookies for a page on the web (the compositor
        // allows this process's site's only); a file's page keeps its own.
        if (const web::Url u = web::parseUrl(page_url); u.scheme == "http" || u.scheme == "https")
            host.cookie = [](const std::string& url, const std::string* set) { return fbx::xkit::documentCookie(url, set); };
        // localStorage, kept the same way and for the same pages.
        if (host.cookie) {
            namespace kept = fbx::shared::site_storage;
            using Change = web::PageScript::Host::StorageChange;
            host.storage_read = [](const std::string& url) -> std::optional<std::vector<std::pair<std::u16string, std::u16string>>> {
                const auto got = fbx::xkit::siteStorage(url, nullptr);
                std::vector<kept::Change> list;
                if (!got || !kept::decode(*got, list)) return std::nullopt;
                std::vector<std::pair<std::u16string, std::u16string>> all;
                for (auto& c : list)
                    if (c.op == 'S') all.emplace_back(std::move(c.key), std::move(c.value));
                return all;
            };
            host.storage_write = [](const std::string& url, const std::vector<Change>& changes) {
                std::string text;
                for (const Change& c : changes) kept::encode(text, c.kind == Change::Set ? 'S' : c.kind == Change::Remove ? 'D' : 'C', c.key, c.value);
                return fbx::xkit::siteStorage(url, &text).has_value();
            };
            // IndexedDB: asked aside, answered here.
            host.idb = [this, weak](const std::string& url, std::string request, std::function<void(std::optional<std::string>)> done) {
                fbx::aside([this, weak, url, request = std::move(request), done = std::move(done)] {
                    std::optional<std::string> got = fbx::xkit::siteDatabaseBlocking(url, request);
                    XApplication::post([this, weak, done, got = std::move(got)] {
                        std::shared_ptr<Page> p = weak.lock();
                        if (!p || !p->script) return;
                        done(got);
                        if (dirtied(p)) node_->scriptChanged();
                    });
                });
            };
        }
        // The camera: for the page shown on the web (or this computer's own), not for a frame's.
        if (const web::Url u = web::parseUrl(page_url); !frame && (u.scheme == "http" || u.scheme == "https")) {
            host.camera_open = [this, weak] { XApplication::post([this, weak] { if (auto p = weak.lock()) askCamera(p); }); };
            host.camera_close = [this, weak] { XApplication::post([this, weak] { if (auto p = weak.lock(); p && p == camera_page_.lock()) stopCamera(false); }); };
        }
        // Web Audio: heard once somebody has clicked or typed in the page (as videos are).
        host.audio_out = [raw](std::function<void(int16_t*, size_t, int)> fill) -> std::shared_ptr<web::PageScript::Host::AudioOut> {
            struct Out : web::PageScript::Host::AudioOut {
                fbx::xkit::AudioStream stream;
                Out(fbx::xkit::XBusClient& bus, std::function<void(int16_t*, size_t, int)> f)
                    : stream(bus, [f = std::move(f)](int16_t* out, size_t frames) { f(out, frames, fbx::xkit::AudioStream::kRate); return true; }) {}
                void pause(bool on) override { stream.pause(on); }
            };
            fbx::xkit::XBusClient* bus = XApplication::getBus();
            if (!bus || !(raw->activated || std::chrono::steady_clock::now() - g_last_activation < std::chrono::seconds(5))) return nullptr;
            return std::make_shared<Out>(*bus, std::move(fill));
        };
        host.decode_audio = [this, weak](std::string bytes, int rate, std::function<void(std::optional<std::vector<std::vector<float>>>)> done) {
            decodeAside(weak, [this, weak, rate, bytes = std::move(bytes), done = std::move(done)] {
                if (weak.expired()) return;   // (the page has gone)
                auto got = std::make_shared<std::optional<std::vector<std::vector<float>>>>(std::in_place);
                std::string error;
                if (!fbx::xkit::decodeSound(bytes, rate, **got, error)) got->reset();
                XApplication::post([this, weak, done, got] {
                    std::shared_ptr<Page> p = weak.lock();
                    if (!p || !p->script) return;
                    done(std::move(*got));
                    if (dirtied(p)) node_->scriptChanged();
                });
            });
        };
        // <video>: played here (see VideoPlayer). One with autoplay starts once laid out;
        // the rest when a script plays them. <audio> (in the page or made by a script:
        // new Audio(url)) the same way, with nothing to show.
        host.media_control = [this, weak](const web::Node* n, const std::string& op, double value) {
            std::shared_ptr<Page> p = weak.lock();
            if (!p || !(n->isHtml("video") || n->isHtml("audio"))) return;
            if (std::getenv("XWEB_DEBUG_IMAGES")) {
                const auto it = p->videos.find(n);
                std::fprintf(stderr, "[video] %s %.3f (%s)\n", op.c_str(), value,
                             it == p->videos.end() ? "no player" : it->second->decoder ? "playing" : it->second->loading ? "opening" : "not opened");
            }
            if (op == "camera") {
                p->videos.erase(n);
                node_->picturesOf(p.get())->images.erase(web::videoSource(n));
                node_->contentCame();
                if (value == 0) return;
                auto v = std::make_shared<VideoPlayer>();
                v->camera = true;
                p->videos[n] = v;
                if (camera_ && camera_page_.lock() == p) cameraPicture(p, n, *v);   // (it's on: its latest)
                return;
            }
            if (op == "load") {
                p->videos.erase(n);
                node_->picturesOf(p.get())->images.erase(web::videoSource(n));
                node_->contentCame();
                // And fetched now, shown or not, preload="none" or not, as browsers do when
                // a script asks: apple.com's waits for "canplay" before it plays its videos,
                // and takes them away if they haven't started in 4 seconds. (A MediaSource's
                // starts with what the page appends.)
                if (const web::Url u = web::parseUrl(videoUrl(*p, n)); u.scheme == "http" || u.scheme == "https") loadVideo(p, n);
                return;
            }
            if (op == "keys" && !p->videos.count(n)) return;   // (it has them for when it's loaded)
            std::shared_ptr<VideoPlayer>& v = p->videos[n];
            if (!v) {
                v = std::make_shared<VideoPlayer>();
                v->muted = n->attr("muted") != nullptr;
            }
            // Played, unmuted or turned up once the user has clicked or typed in the page (or
            // a click or key just now): it may be heard. A page that starts its video muted
            // and unmutes it from its own button stayed silent when only a play counted.
            if ((op == "play" || op == "muted" || op == "volume") &&
                (p->activated || std::chrono::steady_clock::now() - g_last_activation < std::chrono::seconds(5)))
                v->sound_allowed = true;
            if (op == "play") v->want_play = true, v->rate = value > 0 ? value : 1;
            else if (op == "pause") v->want_play = false;
            else if (op == "muted") v->muted = value != 0;
            else if (op == "volume") v->volume = value;
            if (op == "muted" || op == "volume" || op == "play") syncSound(*v);
            else if (op == "seek") v->seek_to = value;
            else if (op == "rate") v->rate = value;
            if (v->decoder) {
                v->decoder->setRate(v->rate);
                if (op == "seek") v->decoder->seek(value);
                if (op == "play") v->decoder->play();   // (its "playing" is the page script's to say, as it's loaded)
                if (op == "pause") v->decoder->pause();
                return;
            }
            if (v->camera) return;   // (nothing to load or hold: it's as it comes)
            // (Keys came: tried again with them. Any it was opened with, it has.)
            if (op == "keys" && !std::exchange(v->needs_keys, false)) return;
            if (op == "play" || op == "keys") loadVideo(p, n);
        };
        host.media_state = [weak](const web::Node* n) -> std::optional<web::PageScript::Host::MediaState> {
            std::shared_ptr<Page> p = weak.lock();
            if (!p) return std::nullopt;
            web::PageScript::Host::MediaState st;
            const auto it = p->videos.find(n);
            if (it != p->videos.end() && it->second->camera && it->second->shown_w) {
                st.loaded = true;
                st.duration = std::numeric_limits<double>::infinity();
                st.time = std::chrono::duration<double>(std::chrono::steady_clock::now() - it->second->camera_from).count();
                st.width = it->second->shown_w;
                st.height = it->second->shown_h;
                return st;
            }
            if (it == p->videos.end() || !it->second->decoder) return st;
            const auto& d = *it->second->decoder;
            st.loaded = true;
            st.ended = d.ended();
            st.duration = d.duration();
            st.time = d.position();
            st.width = d.width();
            st.height = d.height();
            return st;
        };
        page->video_laid_out = [this, weak](const web::Node* n) {
            std::shared_ptr<Page> p = weak.lock();
            if (!p || !n->attr("autoplay")) return;
            if (p.get() == node_->page())
                if (std::shared_ptr<Page> frame = node_->frameOwning(n)) {
                    if (frame->video_laid_out) frame->video_laid_out(n);
                    return;
                }
            if (p->videos.count(n)) return;
            p->videos[n] = std::make_shared<VideoPlayer>();
            p->videos[n]->muted = n->attr("muted") != nullptr;
            XApplication::post([this, weak, n] {
                if (std::shared_ptr<Page> q = weak.lock()) loadVideo(q, n);
            });
        };
        // (The page was laid out before this: its autoplay videos already shown, now started.)
        XApplication::post([this, weak] {
            std::shared_ptr<Page> p = weak.lock();
            if (!p || !p->doc || p.get() != node_->page()) return;
            std::vector<const web::Node*> todo{p->doc->root()};
            while (!todo.empty()) {
                const web::Node* n = todo.back();
                todo.pop_back();
                if (n->isHtml("video") && n->attr("autoplay") && node_->boxOf(n) && p->video_laid_out) p->video_laid_out(n);
                for (auto it = n->children.rbegin(); it != n->children.rend(); ++it) todo.push_back(*it);
            }
        });
        // fetch() and XMLHttpRequest. The broker can't show us a response's headers, so
        // there's no CORS check to make; instead: cookies only for the page's own origin,
        // and nothing on this machine or the local network for a page that isn't there.
        // What a page's script may not reach: only http and https, and nothing on this machine
        // or the local network for a page that isn't there.
        const auto refusal = [page_url](const web::PageScript::Host::Request& req) {
            web::PageScript::Host::Response refused;
            const web::Url target = web::parseUrl(req.url);
            const web::Url origin = web::parseUrl(page_url);
            const auto local = [](const std::string& authority) {
                std::string host = authority.substr(0, authority.rfind(':') == std::string::npos || authority.find(']') != std::string::npos ? authority.size() : authority.rfind(':'));
                if (host.starts_with("[")) return host == "[::1]" || host.starts_with("[fc") || host.starts_with("[fd") || host.starts_with("[fe80");
                if (host == "localhost" || host.ends_with(".localhost") || host.ends_with(".local")) return true;
                int a = -1, b = -1;
                if (std::sscanf(host.c_str(), "%d.%d.", &a, &b) == 2)
                    return a == 127 || a == 10 || a == 0 || (a == 192 && b == 168) || (a == 172 && b >= 16 && b <= 31) || (a == 169 && b == 254);
                return false;
            };
            const bool same_origin = target.scheme == origin.scheme && target.authority == origin.authority;
            if (target.scheme != "http" && target.scheme != "https") {
                refused.error = "only http and https can be fetched";
            } else if (!same_origin && local(target.authority) && !local(origin.authority)) {
                refused.error = "a page on the web can't reach this machine or the local network";
            }
            (void)same_origin;
            return refused.error;
        };
        // The response as the page script has it.
        const auto answer = [](const web::PageScript::Host::Request& req, fbx::xkit::WebFetchResult got) {
            web::PageScript::Host::Response r;
            r.ok = got.ok();
            r.status = static_cast<int>(got.http_status);
            r.url = got.final_url.empty() ? req.url : got.final_url;
            r.content_type = lowerCase(got.content_type);
            r.body = std::move(got.body);
            r.headers = std::move(got.headers);
            // XWEB_DEBUG_FETCH=1: what each page fetch came to.
            if (std::getenv("XWEB_DEBUG_FETCH"))
                std::fprintf(stderr, "[fetch] %s %s: %s status %d, %zu bytes%s%s\n", req.method.c_str(), req.url.c_str(), r.ok ? "ok" : "FAILED", r.status,
                             r.body.size(), req.body.empty() ? "" : " | sent: ", req.body.substr(0, 4000).c_str());
            if (!r.ok) r.error = got.status == fbx::shared::FetchStatus::Denied ? "this address isn't allowed"
                                 : got.status == fbx::shared::FetchStatus::TooLarge ? "the response is too large"
                                 : got.status == fbx::shared::FetchStatus::Unavailable ? "the connection service isn't running"
                                 : "the site can't be reached";
            return r;
        };
        host.fetch_sync = [refusal, answer](const web::PageScript::Host::Request& req) -> std::optional<web::PageScript::Host::Response> {
            web::PageScript::Host::Response refused;
            refused.error = refusal(req);
            if (!refused.error.empty()) return refused;
            // Waited for on this thread, as long as a page's request may take (a browser's too).
            return answer(req, scriptWebBlocking(req.method, req.url, req.headers, req.body, req.cookies, std::chrono::seconds(30)));
        };
        host.fetch = [this, weak, refusal, answer](const web::PageScript::Host::Request& req, std::function<void(web::PageScript::Host::Response)> done) {
            web::PageScript::Host::Response refused;
            refused.error = refusal(req);
            if (!refused.error.empty()) {
                XApplication::post([weak, done, refused] {
                    if (weak.lock()) done(refused);
                });
                return;
            }
            fbx::aside([this, weak, req, answer, done = std::move(done)] {
                // The fetch algorithm (script_fetch.cc) chose the headers and the cookies;
                // this only carries the request, method, headers and all.
                web::PageScript::Host::Response r = answer(req, scriptWebBlocking(req.method, req.url, req.headers, req.body, req.cookies));
                XApplication::post([this, weak, done, r = std::move(r)] {
                    std::shared_ptr<Page> p = weak.lock();
                    if (!p || !p->script) return;
                    done(r);
                    if (dirtied(p)) node_->scriptChanged();
                });
            });
        };
        // The same, the body given as it arrives (a video's bytes as they come): asked of
        // xfetch as a stream. Not a GET, which may come from what's kept between visits and
        // is asked for whole.
        host.fetch_pieces = [this, weak, refusal, answer](const web::PageScript::Host::Request& req, std::function<void(web::PageScript::Host::Response)> head,
                                                          std::function<bool(std::string, bool, std::string)> piece) {
            web::PageScript::Host::Response refused;
            refused.error = refusal(req);
            if (!refused.error.empty()) {
                XApplication::post([weak, head, refused] {
                    if (weak.lock()) head(refused);
                });
                return;
            }
            fbx::aside([this, weak, req, answer, head = std::move(head), piece = std::move(piece)] {
                fbx::xkit::WebFetchStream got;
                if (req.method == "GET" || req.method == "HEAD") got.head = scriptWebBlocking(req.method, req.url, req.headers, req.body, req.cookies);
                else got = fbx::xkit::scriptWebStreamBlocking(req.method, req.url, req.headers, req.body, req.cookies);
                const bool streamed = static_cast<bool>(got.stream);
                web::PageScript::Host::Response r = answer(req, std::move(got.head));
                const bool ok = r.ok;
                std::string body = std::exchange(r.body, {});
                XApplication::post([this, weak, head, piece, r = std::move(r), body = std::move(body), streamed]() mutable {
                    std::shared_ptr<Page> p = weak.lock();
                    if (!p || !p->script) return;
                    const bool came = r.ok;
                    head(std::move(r));
                    if (came && !streamed) (void)piece(std::move(body), true, {});   // all of it at once
                    if (dirtied(p)) node_->scriptChanged();
                });
                if (!ok || !streamed) return;
                // What has come and not been given yet: one call on this window's thread
                // takes all of it, however many pieces it came in meanwhile.
                struct Come {
                    std::mutex  mutex;
                    std::string bytes;
                    bool        end = false, failed = false, posted = false;
                    bool        enough = false;   // the page wants no more of it (aborted, or its stream cancelled)
                };
                auto come = std::make_shared<Come>();
                using Piece = fbx::xkit::WebFetchStream::Piece;
                for (;;) {
                    std::string bytes;
                    const Piece how = got.next(bytes, std::chrono::seconds(1));
                    // The page has gone: dropping the stream stops the transfer (looked at
                    // each second, however long its server says nothing).
                    if (weak.expired()) return;
                    bool post = false;
                    const bool end = how != Piece::Data && how != Piece::Waiting;
                    {
                        std::lock_guard lock(come->mutex);
                        // (Nor one the page has given up: youtube.com's previews, one for each
                        // video the pointer rests on, went on to their ends, and the pictures
                        // scrolled to took 3 s each to come.)
                        if (come->enough) return;
                        if (how == Piece::Waiting) continue;
                        come->bytes += bytes;
                        come->end = end;
                        come->failed = how == Piece::Failed;
                        post = !std::exchange(come->posted, true);
                    }
                    if (post)
                        XApplication::post([this, weak, piece, come] {
                            std::string bytes;
                            bool end = false, failed = false;
                            {
                                std::lock_guard lock(come->mutex);
                                bytes.swap(come->bytes);
                                end = come->end;
                                failed = come->failed;
                                come->posted = false;
                            }
                            std::shared_ptr<Page> p = weak.lock();
                            if (!p || !p->script) return;
                            if (!piece(std::move(bytes), end, failed ? "the connection was lost" : "")) {
                                std::lock_guard lock(come->mutex);
                                come->enough = true;
                            }
                            if (dirtied(p)) node_->scriptChanged();
                        });
                    if (end) return;
                }
            });
        };
        // WebSockets: xfetch connects and speaks the protocol (fbx::xkit::openWebSocketBlocking),
        // and the messages come and go on a stream of this page's own (shared/web_socket_stream.h):
        // a thread reads it, its events posted here; another writes what the page sends, so a
        // page sending a lot doesn't hold up this thread.
        host.web_socket = [this, weak](const std::string& url, const std::string& origin, const std::string& protocols,
                                       std::function<void(web::PageScript::Host::SocketEvent)> event) -> std::shared_ptr<web::PageScript::Host::Socket> {
            using Event = web::PageScript::Host::SocketEvent;
            namespace ws = fbx::shared::web_socket;
            struct State {
                std::mutex mu;
                std::condition_variable cv;
                fbx::xserver::UniqueFd stream;
                std::deque<std::string> outbox;   // frames, as written
                size_t queued = 0;                // their bytes
                bool opened = false;              // the server's said yes
                bool done = false;                // the page dropped it, or it ended
                void end() {
                    std::lock_guard<std::mutex> lk(mu);
                    done = true;
                    if (stream) ::shutdown(stream.get(), SHUT_RDWR);
                    cv.notify_all();
                }
            };
            struct Link : web::PageScript::Host::Socket {
                std::shared_ptr<State> st;
                ~Link() override { st->end(); }   // the page went: so does the connection
                void queue(std::string frame) {
                    std::lock_guard<std::mutex> lk(st->mu);
                    if (st->done || !st->opened) return;
                    if (st->queued + frame.size() > 64u << 20) {   // it's not being read: give up on it
                        st->done = true;
                        if (st->stream) ::shutdown(st->stream.get(), SHUT_RDWR);
                    } else {
                        st->queued += frame.size();
                        st->outbox.push_back(std::move(frame));
                    }
                    st->cv.notify_all();
                }
                void send(bool binary, std::string data) override {
                    if (data.size() <= ws::kMaxMessage) queue(ws::frame(binary ? 'B' : 'T', data));
                }
                void close(uint16_t code, std::string reason) override {
                    bool opened;
                    {
                        std::lock_guard<std::mutex> lk(st->mu);
                        opened = st->opened;
                    }
                    if (opened) queue(ws::frame('C', ws::closePayload(code, reason)));
                    else st->end();   // still connecting: given up on (its close comes as a failure)
                }
            };
            auto st = std::make_shared<State>();
            auto link = std::make_shared<Link>();
            link->st = st;
            const bool debug = std::getenv("XWEB_DEBUG_SOCKETS") != nullptr;
            const auto deliver = [this, weak, event](Event e) {
                XApplication::post([this, weak, event, e = std::move(e)]() mutable {
                    std::shared_ptr<Page> p = weak.lock();
                    if (!p || !p->script) return;
                    event(std::move(e));
                    if (dirtied(p)) node_->scriptChanged();
                });
            };
            fbx::aside([st, url, origin, protocols, deliver, debug] {
                fbx::xkit::WebSocketResult r = fbx::xkit::openWebSocketBlocking(url, origin, protocols, true);
                {
                    std::lock_guard<std::mutex> lk(st->mu);
                    if (r.ok() && !st->done) st->stream = std::move(r.stream);
                }
                Event ended;   // (1006, not clean, unless the server said otherwise)
                if (!st->stream) {
                    if (debug) std::fprintf(stderr, "[socket] %s: couldn't be opened (status %d)\n", url.c_str(), static_cast<int>(r.status));
                    deliver(ended);
                    return;
                }
                const int fd = st->stream.get();
                fbx::aside([st, fd] {
                    std::unique_lock<std::mutex> lk(st->mu);
                    while (true) {
                        st->cv.wait(lk, [&] { return st->done || !st->outbox.empty(); });
                        if (st->outbox.empty()) return;   // (done)
                        std::string frame = std::move(st->outbox.front());
                        st->outbox.pop_front();
                        lk.unlock();
                        const bool written = ws::writeAll(fd, frame);
                        lk.lock();
                        st->queued -= frame.size();
                        if (!written) return;
                    }
                });
                ws::Reader reader;
                while (auto m = ws::readMessage(fd, reader)) {
                    if (m->kind == 'O') {
                        const size_t eol = m->payload.find('\n');
                        Event e;
                        e.kind = Event::Open;
                        e.data = m->payload.substr(0, eol);
                        if (eol != std::string::npos) e.extensions = m->payload.substr(eol + 1);
                        {
                            std::lock_guard<std::mutex> lk(st->mu);
                            st->opened = true;
                        }
                        if (debug) std::fprintf(stderr, "[socket] %s: open (protocol '%s')\n", url.c_str(), e.data.c_str());
                        deliver(std::move(e));
                    } else if (m->kind == 'T' || m->kind == 'B') {
                        Event e;
                        e.kind = Event::Message;
                        e.binary = m->kind == 'B';
                        e.data = std::move(m->payload);
                        if (debug) std::fprintf(stderr, "[socket] %s: message, %zu bytes%s%s\n", url.c_str(), e.data.size(), e.binary ? "" : ": ", e.binary ? "" : e.data.substr(0, 300).c_str());
                        deliver(std::move(e));
                    } else if (m->kind == 'C' && m->payload.size() >= 3) {
                        ended.clean = m->payload[0] == '\1';
                        ended.code = ws::closeCode(std::string_view(m->payload).substr(1));
                        ended.data = m->payload.substr(3);
                        break;
                    } else if (m->kind == 'E') {
                        if (debug) std::fprintf(stderr, "[socket] %s: failed: %s\n", url.c_str(), m->payload.c_str());
                        break;
                    }
                }
                if (debug) std::fprintf(stderr, "[socket] %s: closed (%u%s)\n", url.c_str(), ended.code, ended.clean ? ", clean" : "");
                st->end();
                deliver(std::move(ended));
            });
            return link;
        };
        // postMessage: a page's to its frames, a frame's to its page; each where its
        // target origin allows, as a task of the other's.
        {
            host.post_to_frame = [this, from = webOrigin(page->url)](const web::Node* iframe, std::shared_ptr<const web::CrossMessage> m, const std::string& target) {
                std::shared_ptr<Page> child = node_->framePage(iframe);
                if (std::getenv("XWEB_DEBUG_FRAMES"))
                    std::fprintf(stderr, "[frame] page -> %s (for %s)%s\n", child ? child->url.substr(0, 80).c_str() : "(no frame page)", target.c_str(),
                                 child && child->script && originAllows(target, child->url) ? "" : ", not delivered");
                if (!child || !child->script || child->live_in || !originAllows(target, child->url)) return;
                XApplication::post([this, weak = std::weak_ptr<Page>(child), m, from] {
                    std::shared_ptr<Page> c = weak.lock();
                    if (!c || !c->script) return;
                    c->script->receiveMessage(m, from, nullptr);
                    if (dirtied(c)) node_->frameChanged();
                });
            };
        }
        if (frame) {
            host.framed = true;
            host.post_to_top = [this, from = webOrigin(page->url)](std::shared_ptr<const web::CrossMessage> m, const std::string& target) {
                XApplication::post([this, m, from, target] {
                    Page* top = node_->page();
                    if (!top || !top->script || !originAllows(target, top->url)) return;
                    top->script->receiveMessage(m, from, nullptr);
                    if (dirtied(top)) node_->scriptChanged();
                });
            };
            host.post_to_parent = [this, weak = std::weak_ptr<Page>(page), from = webOrigin(page->url)](std::shared_ptr<const web::CrossMessage> m, const std::string& target) {
                XApplication::post([this, weak, m, from, target] {
                    std::shared_ptr<Page> child = weak.lock();
                    std::shared_ptr<Page> parent = child ? node_->parentOf(child.get()) : nullptr;
                    Page* top = parent.get();
                    const web::Node* iframe = child ? node_->frameOf(child.get()) : nullptr;
                    if (std::getenv("XWEB_DEBUG_FRAMES"))
                        std::fprintf(stderr, "[frame] %s -> page (for %s)%s\n", child ? child->url.substr(0, 80).c_str() : "(gone)", target.c_str(),
                                     iframe && top && top->script && originAllows(target, top->url) ? "" : ", not delivered");
                    if (!iframe || !top || !top->script || !originAllows(target, top->url)) return;
                    top->script->receiveMessage(m, from, iframe);
                    if (dirtied(top)) node_->scriptChanged();
                });
            };
            // Its page's other frames by their names (<iframe name>), and a message to one:
            // delivered if the target origin allows, its source that frame's name.
            const auto framesNamed = [this](const std::weak_ptr<Page>& weak, const std::string* only) {
                std::vector<const web::Node*> out;
                std::shared_ptr<Page> child = weak.lock();
                std::shared_ptr<Page> parent = child ? node_->parentOf(child.get()) : nullptr;
                const web::Node* own = child ? node_->frameOf(child.get()) : nullptr;
                if (!parent || !parent->doc) return out;
                std::vector<const web::Node*> todo{parent->doc->root()};
                for (size_t seen = 0; !todo.empty() && seen < 200000 && out.size() < 64; ++seen) {
                    const web::Node* n = todo.back();
                    todo.pop_back();
                    todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
                    if (!n->isHtml("iframe") || n == own) continue;
                    const std::string* name = n->attr("name");
                    if (name && !name->empty() && (!only || *name == *only)) out.push_back(n);
                }
                return out;
            };
            host.sibling_names = [framesNamed, weak = std::weak_ptr<Page>(page)] {
                std::vector<std::string> names;
                for (const web::Node* n : framesNamed(weak, nullptr)) names.push_back(*n->attr("name"));
                return names;
            };
            host.post_to_sibling = [this, framesNamed, weak = std::weak_ptr<Page>(page), from = webOrigin(page->url)](
                                       const std::string& name, std::shared_ptr<const web::CrossMessage> m, const std::string& target) {
                XApplication::post([this, framesNamed, weak, name, m, from, target] {
                    const std::vector<const web::Node*> found = framesNamed(weak, &name);
                    std::shared_ptr<Page> child = weak.lock();
                    const web::Node* own = child ? node_->frameOf(child.get()) : nullptr;
                    std::shared_ptr<Page> sib = found.empty() ? nullptr : node_->framePage(found.front());
                    const std::string* own_name = own ? own->attr("name") : nullptr;
                    if (std::getenv("XWEB_DEBUG_FRAMES"))
                        std::fprintf(stderr, "[frame] %s -> frame %s (for %s)%s\n", child ? child->url.substr(0, 80).c_str() : "(gone)", name.c_str(), target.c_str(),
                                     sib && sib->script && originAllows(target, sib->url) ? "" : ", not delivered");
                    if (!sib || !sib->script || sib->live_in || !originAllows(target, sib->url)) return;
                    sib->script->receiveSiblingMessage(m, from, own_name ? *own_name : std::string{});
                    if (dirtied(sib)) node_->frameChanged();
                });
            };
            // Not the page's: where things are on it, its scrolling, its links. (Its media
            // are its own: played as the page's are.)
            host.console = consoleTo("frame");
            // Going elsewhere by its script: the frame does (or by a target of its, another frame,
            // or the window just after a click in it), not from inside the event.
            const auto sent = [this, framesNamed, weak = std::weak_ptr<Page>(page), sandbox = sandboxOf(frame)](
                                  const web::FormSubmission& sub, const std::string& where, bool form, bool again) {
                XApplication::post([this, framesNamed, weak, sandbox, sub, where, form, again] {
                    const std::shared_ptr<Page> from = weak.lock();
                    const web::Node* iframe = from ? node_->frameOf(from.get()) : nullptr;
                    if (iframe) frameGoes(*from, iframe, framesNamed(weak, &where), sub, where, form, again, sandbox);
                });
            };
            const auto went = [sent](const std::string& url) { sent({url, false, {}, {}}, {}, false, false); };
            host.navigate = went;
            host.address_changed = nullptr;
            host.navigate_instead = [went](const std::string& url, bool) { went(url); };
            host.travel = [sent, raw = page.get()](int by) {
                if (by == 0 && raw->script) sent({web::parseUrl(raw->url).withoutFragment(), false, {}, {}}, {}, false, true);   // (reload; it has no Back of its own yet)
            };
            host.to_fragment = nullptr;
            // Where things are and their styles: as the frame was last laid out (what its
            // script has changed since is laid out with the page's next layout).
            // (what its script has changed since laid out first).
            const auto whose = [this, raw = page.get()](const web::Node* n) -> std::shared_ptr<Page> {
                if (std::shared_ptr<Page> in = node_->liveFrameFor(*raw, n)) return in;
                node_->freshFrame(*raw);
                return std::shared_ptr<Page>(std::shared_ptr<Page>{}, raw);
            };
            host.rect = [this, whose](const web::Node* n) { return node_->frameRectOf(whose(n).get(), n); };
            host.text_rects = [this, whose](const web::Node* n) { return node_->frameTextRectsOf(whose(n).get(), n); };
            host.element_at = [this, raw = page.get()](float x, float y) {
                node_->freshFrame(*raw);
                return node_->frameElementAt(raw, x, y);
            };
            host.copy_text = [raw = page.get()](const std::string& text, const std::string& html) {
                if (!raw->activated || std::chrono::steady_clock::now() - g_last_activation > std::chrono::seconds(5)) return false;
                auto* bus = XApplication::getBus();
                if (bus) toClipboard(*bus, text, html);
                return bus != nullptr;
            };
            host.select_page = [this, raw = page.get()](const web::Node* root, const web::PageScript::Host::PageSelection* s) {
                if (s) node_->freshFrame(*raw);
                node_->selectPage(root, s);
            };
            host.computed_style = [this, whose](const web::Node* n) { return node_->frameComputedStyle(whose(n).get(), n); };
            host.computed_value = [this, whose](const web::Node* n, const std::string& name) { return node_->frameComputedValue(whose(n).get(), n, name); };
            const auto targetOf = [](const web::Node* n, const web::Node* by) {
                const std::string* t = by ? by->attr("formtarget") : nullptr;
                if (!t) t = n->attr("target");
                return t ? *t : std::string{};
            };
            host.activate = [this, sent, targetOf, weak = std::weak_ptr<Page>(page)](const web::Node* n) {   // (a frame's "Attach" button, a link its script clicks)
                if (web::controlKind(n) == web::ControlKind::File) chooseFile(weak.lock(), n);
                else if (web::controlKind(n) == web::ControlKind::Color) chooseColour(weak.lock(), n);
                const std::shared_ptr<Page> in = weak.lock();
                if (!in) return;
                if (web::isSubmitButton(web::controlKind(n))) {
                    const web::Node* form = web::formOwner(n);
                    if (!form || web::isDisabled(n) || (in->script && !in->script->submit(const_cast<web::Node*>(form), const_cast<web::Node*>(n)))) return;
                    if (auto sub = web::submitForm(form, n, in->forms, in->base, in->charset)) sent(*sub, targetOf(form, n), true, false);
                    return;
                }
                for (const web::Node* a = n; a; a = a->parent)
                    if (a->isHtml("a") && a->attr("href")) {
                        sent({web::resolveUrl(in->base, *a->attr("href")), false, {}, {}}, targetOf(a, nullptr), false, false);
                        return;
                    }
            };
            host.submit = [sent, targetOf, raw = page.get()](const web::Node* form, const web::Node* by) {
                if (auto sub = web::submitForm(form, by, raw->forms, raw->base, raw->charset)) sent(*sub, targetOf(form, by), true, false);
            };
            // The keyboard to a field of its own (a code's next box): while it has it, or
            // nothing on the page has; never out of a field being typed in.
            host.focus = [this, weak = std::weak_ptr<Page>(page)](const web::Node* n) {
                const std::shared_ptr<Page> in = weak.lock();
                if (!in || !web::isFocusable(n) || in->forms.focused == n || !node_->frameOf(in.get())) return;
                if (node_->keysPage() != in.get()) {
                    const Page* has = node_->keysPage();
                    if (!on_keys_to || (has && has->forms.focused)) return;   // (a press in the frame has let go of the page's field)
                    on_keys_to(in);
                    if (node_->keysPage() != in.get()) return;
                }
                auto* from = const_cast<web::Node*>(in->forms.focused);
                in->forms.moveTo(n);
                if (on_field) on_field();
                node_->setRing(nullptr, nullptr);
                node_->frameChanged();
                node_->invalidate();
                tellFocus(*in, from, const_cast<web::Node*>(n));
            };
            host.blur = [this, raw = page.get()](const web::Node* n) {
                if (!n || raw->forms.focused != n) return;
                raw->forms.moveTo(nullptr);
                if (on_field) on_field();
                node_->setRing(nullptr, nullptr);
                node_->frameChanged();
                node_->invalidate();
                tellFocus(*raw, const_cast<web::Node*>(n), nullptr);
            };
            host.refused = [](const web::Node*, const std::string& why) { if (!why.empty()) Toast::show(why, 4000); };
            // Its page scrolls in the frame, if it's longer.
            host.scroll_to = [this, raw = page.get()](float left, float top) {
                node_->freshFrame(*raw);
                if (raw->doc) node_->scrollBox(raw->doc->documentElement(), left, top);
            };
            host.scroll_y = [this, raw = page.get()] {
                const auto b = raw->doc ? node_->scrolledBox(raw->doc->documentElement()) : std::nullopt;
                return b ? b->at.y : 0.0f;
            };
            host.scroll_x = [this, raw = page.get()] {
                const auto b = raw->doc ? node_->scrolledBox(raw->doc->documentElement()) : std::nullopt;
                return b ? b->at.x : 0.0f;
            };
            host.scrolled_box = [this, whose](const web::Node* n) {
                (void)whose(n);   // (laid out as it is now)
                return node_->scrolledFor(n);
            };
            host.scroll_box = [this, whose](const web::Node* n, float left, float top, bool smooth) {
                (void)whose(n);
                node_->scrollByScript(n, left, top, smooth);
            };
        }
        web::PageScript::setLanguage(fbx::xkit::Translator::global().language());
        page->script = std::make_shared<web::PageScript>(*page->doc, std::move(host));
        page->script->begin([raw](const std::string& url) -> std::optional<std::string> {
            // One that has come since (not waited round the event loop for: Hani's ten in a
            // row each let a quarter of a second of other work in).
            if (const auto c = raw->coming_scripts.find(url); c != raw->coming_scripts.end() && c->second.wait_for(std::chrono::seconds(0)) == std::future_status::ready && c->second.get()) {
                raw->scripts[url] = *c->second.get();
                raw->coming_scripts.erase(c);
            }
            const auto it = raw->scripts.find(url);
            if (it == raw->scripts.end()) return std::nullopt;
            return it->second;
        });
        if (dirtied(page)) node_->scriptChanged();
    }

    // What a <video> plays: its src, or the first <source> of a kind we play.
    static std::string videoUrl(const Page& page, const web::Node* n) {
        const auto playable = [](const std::string* type) {
            if (!type || type->empty()) return true;
            const std::string t = lowerCase(*type);
            return t.find("mpegurl") == std::string::npos && t.find("dash") == std::string::npos;
        };
        if (const std::string* src = n->attr("src"); src && !src->empty()) return web::resolveUrl(page.base, *src);
        for (const web::Node* c : n->children)
            if (c->isHtml("source"))
                if (const std::string* src = c->attr("src"); src && !src->empty() && playable(c->attr("type"))) return web::resolveUrl(page.base, *src);
        return {};
    }

    // Fetches and opens a video, off the UI thread; then shows its first frame and says so
    // (and plays it, if that's been asked for, or it has autoplay).
    // A video's sound as the page and the user have it: heard (its stream opened with the
    // audio service the first time) when not muted and started by the user; else silent.
    void syncSound(VideoPlayer& v) {
        if (!v.decoder) return;
        const bool heard = !v.muted && v.sound_allowed && v.decoder->hasAudio();
        v.decoder->setVolume(v.volume);
        if (heard && !v.stream_asked) {
            v.stream_asked = true;
            const int fd = v.decoder->attachAudio();
            fbx::xkit::XBusClient* bus = XApplication::getBus();
            if (fd < 0 || !bus) {
                if (fd >= 0) ::close(fd);
            } else {
                fbx::shared::AudioStreamRequest req{};
                req.sample_rate_ = 44100;
                req.channels_ = 2;
                req.bit_depth_ = 16;
                req.buffer_size_ = static_cast<uint32_t>(v.decoder->audioRingBytes());
                req.flags_ = fbx::shared::kAudioStreamClocked;
                std::weak_ptr<VideoPlayer> wv;   // (the reply's id, for closing it)
                VideoPlayer* raw = &v;
                bus->Call("com.freebsdx.Audio", static_cast<uint32_t>(fbx::shared::AudioOpcode::OpenStream),
                          {reinterpret_cast<const uint8_t*>(&req), sizeof(req)},
                          [this, raw](const fbx::shared::XBusMessage& m) {
                              uint32_t id = 0;
                              std::memcpy(&id, m.payload_, sizeof(id));
                              // Still a player of the page shown? (Else it's gone: close it.)
                              bool live = false;
                              if (Page* p = node_->page())
                                  for (auto& [node, pl] : p->videos)
                                      if (pl.get() == raw) live = true;
                              for (const auto& [iframe, child] : node_->framePages())
                                  for (auto& [node, pl] : child->videos)
                                      if (pl.get() == raw) live = true;
                              if (live) raw->stream_id = id;
                              else if (id) {
                                  if (fbx::xkit::XBusClient* b = XApplication::getBus())
                                      b->Call("com.freebsdx.Audio", static_cast<uint32_t>(fbx::shared::AudioOpcode::CloseStream),
                                              {reinterpret_cast<const uint8_t*>(&id), sizeof(id)}, [](const fbx::shared::XBusMessage&) {});
                              }
                          },
                          fbx::xserver::UniqueFd(fd));
            }
        }
        v.decoder->setMuted(!heard);
    }

    void loadVideo(const std::shared_ptr<Page>& page, const web::Node* n) {
        std::shared_ptr<VideoPlayer>& slot = page->videos[n];
        // Another source since its player was made (a script's src, after one with none had
        // failed: dash.js plays before it sets it): a player for that instead.
        const std::string url = videoUrl(*page, n);
        if (slot && slot->camera) return;
        if (slot && !slot->loading && (slot->failed || slot->decoder) && !slot->url.empty() && slot->url != url) slot.reset();
        if (slot && slot->failed && slot->url.empty() && !url.empty()) slot.reset();
        if (!slot) {
            slot = std::make_shared<VideoPlayer>();
            slot->muted = n->attr("muted") != nullptr;
        }
        std::shared_ptr<VideoPlayer> v = slot;
        if (v->camera) return;
        if (v->loading || v->decoder || v->failed || v->needs_keys) return;
        v->url = url;
        v->keys = page->script ? page->script->mediaKeysOf(n) : std::vector<web::MediaKey>{};
        v->loop = n->attr("loop") != nullptr;
        std::weak_ptr<Page> weak = page;
        const auto failed = [weak, n, v] {
            v->failed = true;
            if (auto p = weak.lock(); p && p->script) p->script->mediaEvent(const_cast<web::Node*>(n), "error");
        };
        const web::Url u = web::parseUrl(v->url);
        if (u.scheme == "blob" || (page->script && page->script->mediaSourceOf(n))) {
            v->readable = true;
            loadStreamVideo(page, n, v, failed);
            return;
        }
        // (No source yet: nothing to fail, as a browser waits for one; what's been asked of
        // it, play(), stays for when one comes.)
        if (v->url.empty()) return;
        if (u.scheme != "http" && u.scheme != "https") {
            XApplication::post(failed);
            return;
        }
        v->loading = true;
        const bool same_site = web::sameSite(page->url, v->url);
        std::shared_ptr<VideoParts> parts = page->video_parts[v->url].lock();
        if (!parts) page->video_parts[v->url] = parts = std::make_shared<VideoParts>();
        const bool same_origin = sameOrigin(page->url, v->url), cors = !same_origin && n->attr("crossorigin");
        fbx::aside([this, weak, n, v, failed, same_site, same_origin, cors, parts, page_url = page->url, keys = v->keys] {
            // A part at a time where the server allows (Range), as a browser streams one: a
            // video may be larger than a page may fetch at once (posco.co.kr's: 90 MB).
            constexpr int64_t kChunk = VideoParts::kChunk;
            const std::string referrer = referrerFor(page_url, v->url);
            const auto part = [url = v->url, same_site, cors, origin = originOf(page_url), referrer](int64_t from, int64_t to) {
                std::vector<std::pair<std::string, std::string>> headers{{"Range", "bytes=" + std::to_string(from) + "-" + std::to_string(to)}};
                if (!referrer.empty()) headers.emplace_back("Referer", referrer);
                if (cors) headers.emplace_back("Origin", origin);
                return scriptWebBlocking("GET", url, headers, {}, same_site && !cors);
            };
            auto decoder = std::make_shared<fbx::xkit::VideoDecoder>();
            giveKeys(*decoder, keys);
            bool opened = false;
            int64_t total = 0;
            {
                std::lock_guard<std::mutex> lock(parts->mu);
                total = parts->total;
                v->readable = same_origin || (cors && parts->readable);
            }
            fbx::xkit::WebFetchResult got;
            if (total == 0) {
                got = part(0, kChunk - 1);
                v->readable = same_origin ? sameOrigin(page_url, got.final_url.empty() ? v->url : got.final_url) : cors && letsRead(got, originOf(page_url));
                {
                    std::lock_guard<std::mutex> lock(parts->mu);
                    parts->readable = v->readable;
                }
                if (got.ok() && got.http_status == 206)
                    for (const auto& [k, val] : got.headers)
                        if (k == "content-range")
                            if (const size_t slash = val.rfind('/'); slash != std::string::npos) total = std::strtoll(val.c_str() + slash + 1, nullptr, 10);
                if (total > 0 && static_cast<int64_t>(got.body.size()) <= total) {
                    std::promise<std::shared_ptr<const std::string>> first;
                    first.set_value(std::make_shared<const std::string>(std::move(got.body)));
                    std::lock_guard<std::mutex> lock(parts->mu);
                    if (parts->total == 0) {
                        parts->total = total;
                        parts->have[0] = first.get_future().share();
                        parts->order.push_back(0);
                    }
                } else {
                    total = 0;
                }
            }
            if (total > 0) {
                // Each part fetched once, by whichever player wants it first; the others wait for it.
                const auto read = [parts, part, total](int64_t offset, uint8_t* out, int64_t size) -> int64_t {
                    if (offset >= total) return 0;
                    const int64_t index = offset / kChunk;
                    std::shared_future<std::shared_ptr<const std::string>> wait;
                    std::optional<std::promise<std::shared_ptr<const std::string>>> mine;
                    {
                        std::lock_guard<std::mutex> lock(parts->mu);
                        if (const auto it = parts->have.find(index); it != parts->have.end()) {
                            wait = it->second;
                        } else {
                            mine.emplace();
                            wait = mine->get_future().share();
                            parts->have[index] = wait;
                            parts->order.push_back(index);
                            while (parts->order.size() > VideoParts::kKept) {
                                parts->have.erase(parts->order.front());
                                parts->order.pop_front();
                            }
                        }
                    }
                    if (mine) {
                        std::shared_ptr<const std::string> chunk;
                        auto r = part(index * kChunk, std::min(total, (index + 1) * kChunk) - 1);
                        if (r.ok() && r.http_status == 206) chunk = std::make_shared<const std::string>(std::move(r.body));
                        else if (r.ok() && r.http_status == 200 && static_cast<int64_t>(r.body.size()) > index * kChunk)   // the whole thing after all
                            chunk = std::make_shared<const std::string>(r.body.substr(static_cast<size_t>(index * kChunk), static_cast<size_t>(kChunk)));
                        if (!chunk) {   // not kept: asked for again next time
                            std::lock_guard<std::mutex> lock(parts->mu);
                            parts->have.erase(index);
                        }
                        mine->set_value(chunk);
                    }
                    const std::shared_ptr<const std::string> chunk = wait.get();
                    if (!chunk) return -1;
                    const int64_t at = offset - index * kChunk;
                    if (at >= static_cast<int64_t>(chunk->size())) return -1;
                    const int64_t n = std::min<int64_t>(size, static_cast<int64_t>(chunk->size()) - at);
                    std::memcpy(out, chunk->data() + at, static_cast<size_t>(n));
                    return n;
                };
                opened = decoder->open(read, total, web::parseUrl(v->url).path);
            } else if (got.ok() && got.http_status < 400 && !got.body.empty()) {
                // The whole of it came (no ranges here): from memory.
                auto body = std::make_shared<const std::string>(std::move(got.body));
                opened = decoder->open([body](int64_t offset, uint8_t* out, int64_t size) -> int64_t {
                    if (offset >= static_cast<int64_t>(body->size())) return 0;
                    const int64_t n = std::min<int64_t>(size, static_cast<int64_t>(body->size()) - offset);
                    std::memcpy(out, body->data() + offset, static_cast<size_t>(n));
                    return n;
                }, static_cast<int64_t>(body->size()), web::parseUrl(v->url).path);
                total = static_cast<int64_t>(body->size());
            }
            if (std::getenv("XWEB_DEBUG_IMAGES"))
                std::fprintf(stderr, "[video] %s: %s (%lld bytes, %ux%u, %.1f s)\n", v->url.c_str(), opened ? "playing" : "FAILED", static_cast<long long>(total),
                             decoder->width(), decoder->height(), decoder->duration());
            videoOpened(weak, v, n, decoder, opened, failed);
        });
    }

    // ── The camera ──────────────────────────────────────────────────────────────────────
    // A page asked for it: the user's answer for its site, kept, or the question asked; then
    // the desktop's camera (which asks once more, the first time, whether the Browser may).
public:
    std::function<void(const std::string& site)> on_camera_question;   // "" when there's none (any more)
    [[nodiscard]] bool cameraOn() const { return camera_ != nullptr; }
    [[nodiscard]] const std::vector<std::pair<std::string, bool>>& cameraSites() const { return camera_sites_; }
    void answerCamera(bool allow) {
        const std::shared_ptr<Page> p = camera_asked_.lock();
        if (!p || std::chrono::steady_clock::now() - camera_asked_at_ < std::chrono::milliseconds(500)) return;   // (a click meant for the page)
        const std::string site = cameraSite(p->url);
        endCameraQuestion();
        if (p != node_->sharedPage()) return;
        keepCameraAnswer(site, allow);
        if (allow) openCamera(p);
        else sayCamera(p, "NotAllowedError");
    }
    void forgetCameraSite(const std::string& site) {
        keepCameraAnswer(site, std::nullopt);
        if (const std::shared_ptr<Page> p = camera_page_.lock(); p && cameraSite(p->url) == site) stopCamera(true);
    }
    // Let go of, by the page (it knows) or by the user or the desktop (it's told).
    void stopCamera(bool say) {
        const std::shared_ptr<Page> p = camera_page_.lock();
        const bool was = camera_ != nullptr;
        camera_.reset();
        camera_page_.reset();
        if (!was) return;
        XApplication::setTitle(tabTitle());
        XApplication::requestFrame();
        if (say && p) sayCamera(p, "ended");
    }

private:
    // Which site an answer is for: its host and port, as the question names it. "": it can't
    // be kept (not a plain host). Without the scheme, which is right only as long as pages
    // have mediaDevices in secure contexts alone: were that loosened, it must be in here.
    static std::string cameraSite(const std::string& url) {
        std::string site = web::parseUrl(url).authority;
        site = site.substr(site.rfind('@') + 1);
        for (char& c : site) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return site.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.:[]") == std::string::npos ? site : std::string{};
    }
    void askCamera(const std::shared_ptr<Page>& p) {
        const std::string site = cameraSite(p->url);
        if (p != node_->sharedPage() || site.empty()) return sayCamera(p, "NotAllowedError");
        // (The answers as they are now: another tab may have been given one.)
        loadCameraSites([this, weak = std::weak_ptr<Page>(p), site](bool) {
            const std::shared_ptr<Page> page = weak.lock();
            if (!page || page != node_->sharedPage()) return;
            for (const auto& [host, allowed] : camera_sites_)
                if (host == site) return allowed ? openCamera(page) : sayCamera(page, "NotAllowedError");
            camera_asked_ = page;
            camera_asked_at_ = std::chrono::steady_clock::now();
            std::fprintf(stderr, "[camera] asking about %s\n", site.c_str());
            if (on_camera_question) on_camera_question(site);
        });
    }
    void endCameraQuestion() {
        camera_asked_.reset();
        if (on_camera_question) on_camera_question({});
    }
    void openCamera(const std::shared_ptr<Page>& p) {
        fbx::xkit::XBusClient* bus = XApplication::getBus();
        if (!bus) return sayCamera(p, "NotFoundError");
        std::weak_ptr<Page> weak = p;
        bus->Call("com.freebsdx.Camera", static_cast<uint32_t>(fbx::shared::CameraOpcode::Preview), {}, [this, weak, bus](const fbx::shared::XBusMessage&) {
            fbx::xserver::UniqueFd pipe = bus->takeIncomingFd();
            const std::shared_ptr<Page> page = weak.lock();
            if (!page || page != node_->sharedPage()) return;   // (gone meanwhile: the pipe closes, and the camera with it)
            // (None: switched off in Privacy, or the Browser may not, or it's recording for another.)
            if (!pipe) return sayCamera(page, "NotAllowedError");
            camera_page_ = page;
            camera_said_ = false;
            camera_ = std::make_unique<CameraFeed>(std::move(pipe), [this](bool picture) { heardCamera(picture); });
        });
    }
    void heardCamera(bool picture) {
        const std::shared_ptr<Page> p = camera_page_.lock();
        if (!p || p != node_->sharedPage()) return stopCamera(false);
        if (!picture) {
            if (camera_said_) return stopCamera(true);
            stopCamera(false);   // (not one picture came: there's no camera, or it's in use)
            return sayCamera(p, "NotFoundError");
        }
        if (!std::exchange(camera_said_, true)) {
            XApplication::setTitle(tabTitle());
            XApplication::requestFrame();
            sayCamera(p, "on");
            if (!camera_) return;   // (nobody wanted it any more)
        }
        std::vector<const web::Node*> shown;
        for (const auto& [n, v] : p->videos)
            if (v->camera && (v->want_play || !v->shown_w)) shown.push_back(n);
        for (const web::Node* n : shown)   // (a page's own scripts, told of the first, may change the list)
            if (const auto it = p->videos.find(n); it != p->videos.end() && it->second->camera) {
                const std::shared_ptr<VideoPlayer> v = it->second;
                cameraPicture(p, n, *v);
            }
    }
    void sayCamera(const std::shared_ptr<Page>& p, const char* what) {
        if (!p->script) return;
        p->script->cameraSays(what, CameraFeed::kWidth, CameraFeed::kHeight);
        if (dirtied(p)) node_->scriptChanged();
    }
    // The camera's latest picture, as this <video>'s. The first: said as a file's loading is.
    void cameraPicture(const std::shared_ptr<Page>& p, const web::Node* n, VideoPlayer& v) {
        const bool first = !v.shown_w;
        if (hidden_ && !first) return;
        auto image = std::make_shared<LoadedImage>();
        image->pixels = camera_->picture();
        if (image->pixels.empty()) return;
        image->width = CameraFeed::kWidth;
        image->height = CameraFeed::kHeight;
        image->readable = true;   // (the user gave it to the page)
        image->id = nextImageId();
        std::shared_ptr<LoadedImage>& last = node_->picturesOf(p.get())->images[web::videoSource(n)];
        if (last) retireImageId(last->id);
        last = std::move(image);
        v.shown_w = CameraFeed::kWidth;
        v.shown_h = CameraFeed::kHeight;
        if (!first) {
            node_->repaint();
            XApplication::post([] {});   // (the loop comes round to draw it)
            return;
        }
        v.camera_from = std::chrono::steady_clock::now();
        node_->contentCame();
        // (After the script that set it, which may be running now.)
        XApplication::post([this, weak = std::weak_ptr<Page>(p), n] {
            const std::shared_ptr<Page> page = weak.lock();
            if (!page || !page->script) return;
            for (const char* e : {"durationchange", "loadedmetadata", "loadeddata", "canplay", "canplaythrough", "start"}) {
                const auto it = page->videos.find(n);
                if (it == page->videos.end() || !it->second->camera) return;
                if (std::strcmp(e, "start") != 0) page->script->mediaEvent(const_cast<web::Node*>(n), e);
                else if (it->second->want_play) page->script->mediaEvent(const_cast<web::Node*>(n), "playing");
                else if (n->attr("autoplay")) page->script->mediaEvent(const_cast<web::Node*>(n), "autoplay");
            }
            if (dirtied(page)) node_->scriptChanged();
        });
    }
    // Another page is shown: the last one's camera is off, its question gone.
    void cameraFollowsPage() {
        const std::shared_ptr<Page> shown = node_->sharedPage();
        if (camera_ && camera_page_.lock() != shown) stopCamera(true);
        if (camera_asked_at_ != std::chrono::steady_clock::time_point{} && camera_asked_.lock() != shown) {
            camera_asked_at_ = {};
            endCameraQuestion();
        }
    }
    // The answers, "camera-sites": "naver.com=1,other.com=0", the latest first. Asked of the
    // desktop each time and changed there at once, not through AppSettings: that answers with
    // what this tab itself saved last, so a permission taken back in another tab would stand
    // here, and says nothing at all when there's none.
    void cameraSetting(fbx::shared::AppSettingsOpcode op, const std::string& value, std::function<void(const std::string&)> got) {
        fbx::xkit::XBusClient* bus = XApplication::getBus();
        if (!bus) return got({});
        fbx::shared::AppSetting set{};
        constexpr std::string_view kName = "camera-sites";
        std::memcpy(set.name_, kName.data(), kName.size());
        std::memcpy(set.value_, value.data(), std::min(value.size(), sizeof(set.value_) - 1));
        bus->Call("com.freebsdx.AppSettings", static_cast<uint32_t>(op), {reinterpret_cast<const uint8_t*>(&set), sizeof(set)},
                  [got = std::move(got)](const fbx::shared::XBusMessage& m) {
                      fbx::shared::AppSetting kept{};
                      std::memcpy(&kept, m.payload_, sizeof(kept));
                      got(kept.found_ == 1 ? std::string(kept.value_, ::strnlen(kept.value_, sizeof(kept.value_))) : std::string{});
                  });
    }
    void loadCameraSites(std::function<void(bool changed)> then) {
        cameraSetting(fbx::shared::AppSettingsOpcode::Get, {}, [this, then = std::move(then)](const std::string& v) {
            std::vector<std::pair<std::string, bool>> now;
            for (size_t at = 0; at < v.size();) {
                const size_t end = std::min(v.find(',', at), v.size());
                const std::string item = v.substr(at, end - at);
                if (const size_t eq = item.find('='); eq != std::string::npos && eq > 0 && item.size() == eq + 2 && (item[eq + 1] == '0' || item[eq + 1] == '1'))
                    now.emplace_back(item.substr(0, eq), item[eq + 1] == '1');
                at = end + 1;
            }
            const bool changed = now != camera_sites_;
            camera_sites_ = std::move(now);
            then(changed);
        });
    }
    void keepCameraAnswer(const std::string& site, std::optional<bool> allow) {
        loadCameraSites([this, site, allow](bool) {   // (to the list as it is now)
            std::erase_if(camera_sites_, [&](const auto& e) { return e.first == site; });
            if (allow) camera_sites_.emplace(camera_sites_.begin(), site, *allow);
            std::string v;
            for (const auto& [host, allowed] : camera_sites_) {
                const std::string item = host + (allowed ? "=1" : "=0");
                if (v.size() + item.size() + 1 > 215) break;   // (a setting's most; the oldest are asked again)
                if (!v.empty()) v += ',';
                v += item;
            }
            cameraSetting(fbx::shared::AppSettingsOpcode::Set, v, [](const std::string&) {});
            if (on_library) on_library();
        });
    }
    std::unique_ptr<CameraFeed> camera_;
    std::weak_ptr<Page> camera_page_, camera_asked_;   // whose it is; who the user's being asked about
    bool camera_said_ = false;                          // (the page has heard that it's on)
    std::chrono::steady_clock::time_point camera_asked_at_{};
    std::vector<std::pair<std::string, bool>> camera_sites_;
    // The window's title, and so the tab's: with a mark while the page has the camera.
    [[nodiscard]] std::string tabTitle() const {
        const std::string title = node_->title().empty() ? fbx::xkit::tr("Web") : node_->title();
        return camera_ ? std::string(ICON_CAMERA) + " " + title : title;
    }

    static void giveKeys(fbx::xkit::VideoDecoder& decoder, const std::vector<web::MediaKey>& keys) {
        std::vector<fbx::xkit::VideoDecoder::MediaKey> all;
        for (const web::MediaKey& k : keys) all.push_back({k.id, k.key});
        if (!all.empty()) decoder.setKeys(std::move(all));
    }
    // A protected one has no key yet for one of `wanted`: the page is told (once for each try),
    // and it's opened again when it has given some.
    void waitForKeys(const std::weak_ptr<Page>& weak, const std::shared_ptr<VideoPlayer>& v, const web::Node* n, const std::vector<web::MediaKeyId>& wanted) {
        const std::shared_ptr<Page> p = weak.lock();
        if (!p || !p->script) return;
        const auto it = p->videos.find(n);
        if (it == p->videos.end() || it->second != v) return;   // (another's there by now)
        if (p->script->mediaKeysOf(n) != v->keys) return loadVideo(p, n);   // (they came while it was being opened)
        v->needs_keys = true;
        if (!v->stream) {   // (a stream's was said as it was appended)
            std::string said = "encrypted:";
            for (const web::MediaKeyId& id : wanted)
                for (const uint8_t b : id) said += "0123456789abcdef"[b >> 4], said += "0123456789abcdef"[b & 15];
            p->script->mediaEvent(const_cast<web::Node*>(n), said);
        }
        p->script->mediaEvent(const_cast<web::Node*>(n), "waitingforkey");
        if (dirtied(p)) node_->scriptChanged();
    }

    // A video opened (or not), on its loading thread: said to the page, and played if asked.
    void videoOpened(const std::weak_ptr<Page>& weak, const std::shared_ptr<VideoPlayer>& v, const web::Node* n,
                     const std::shared_ptr<fbx::xkit::VideoDecoder>& decoder, bool opened, const std::function<void()>& failed) {
        if (!opened) {
            XApplication::post([this, weak, v, n, failed, wanted = decoder->keysWanted()] {
                v->loading = false;
                if (wanted.empty()) failed();
                else waitForKeys(weak, v, n, wanted);
            });
            return;
        }
        std::weak_ptr<VideoPlayer> wv = v;
        decoder->on_frame = [this, weak, wv, n] {
            auto vp = wv.lock();
            if (!vp || vp->frame_due.exchange(true)) return;   // (one waiting is enough)
            static const bool debug = std::getenv("XWEB_DEBUG_IMAGES") != nullptr;
            const auto posted = std::chrono::steady_clock::now();
            XApplication::post([this, weak, wv, n, posted] {
                if (debug)
                    if (const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - posted).count(); ms > 100)
                        std::fprintf(stderr, "[video] a frame waited %.0f ms for the UI thread\n", ms);
                videoFrame(weak, wv, n);
            });
        };
        decoder->on_ended = [weak, n] {
            XApplication::post([weak, n] {
                if (auto p = weak.lock(); p && p->script) p->script->mediaEvent(const_cast<web::Node*>(n), "ended");
            });
        };
        XApplication::post([this, weak, v, n, decoder] {
            std::shared_ptr<Page> p = weak.lock();
            v->loading = false;
            if (!p) return;
            v->decoder = decoder;
            syncSound(*v);
            decoder->setLoop(v->loop);
            decoder->setRate(v->rate);
            if (v->seek_to >= 0) decoder->seek(v->seek_to);
            videoFrame(weak, v, n);   // its first frame, and its size: laid out again
            node_->contentCame();
            if (!p->script && n->attr("autoplay")) v->want_play = true;   // a page without scripts: autoplay is the browser's
            const bool asked = v->want_play;   // play() before it loaded
            if (asked) decoder->play();
            if (p->script) {
                // (A MediaSource's loading is the page's to say, from what it appended.)
                if (!v->stream)
                    for (const char* e : {"durationchange", "loadedmetadata", "loadeddata", "canplay", "canplaythrough"})
                        p->script->mediaEvent(const_cast<web::Node*>(n), e);
                if (asked) p->script->mediaEvent(const_cast<web::Node*>(n), "playing");
                else if (n->attr("autoplay")) p->script->mediaEvent(const_cast<web::Node*>(n), "autoplay");
            }
            if (p->script && dirtied(p)) node_->scriptChanged();
        });
    }

    // A <video> showing a MediaSource (its src a blob: URL made for one): played from what
    // the page appends to it, the pictures from its video SourceBuffer. (Opening waits, on
    // its own thread, for the stream's first frame.)
    void loadStreamVideo(const std::shared_ptr<Page>& page, const web::Node* n, const std::shared_ptr<VideoPlayer>& v, const std::function<void()>& failed) {
        std::shared_ptr<web::MediaSourceStreams> source;
        if (page->script) {
            const std::string* src = n->attr("src");
            source = page->script->mediaSourceOf(n);
            if (!source) source = page->script->mediaSource(src ? *src : v->url);
            if (!source) source = page->script->mediaSource(v->url);
        }
        if (!source) {
            XApplication::post(failed);
            return;
        }
        // (No SourceBuffer yet: asked again as the page appends to one.)
        std::shared_ptr<web::MediaStream> stream = source->videoStream();
        if (!stream) return;
        v->stream = stream;
        v->audio_stream = source->audioStream();
        // Locked with a key it hasn't been given: not opened, to be refused.
        std::vector<web::MediaKeyId> missing;
        for (const auto& s : {v->stream, v->audio_stream})
            for (const web::MediaKeyId& id : s ? s->keyIds() : std::vector<web::MediaKeyId>{})
                if (std::ranges::none_of(v->keys, [&](const web::MediaKey& k) { return k.id == id; })) missing.push_back(id);
        if (!missing.empty()) return waitForKeys(page, v, n, missing);
        v->loading = true;
        v->stream_cancel = std::make_shared<std::atomic<bool>>(false);
        std::weak_ptr<Page> weak = page;
        fbx::aside([this, weak, n, v, failed, stream, audio = v->audio_stream, cancel = v->stream_cancel, keys = v->keys] {
            auto decoder = std::make_shared<fbx::xkit::VideoDecoder>();
            giveKeys(*decoder, keys);
            if (audio)
                decoder->setAudioSource([audio, cancel](int64_t offset, uint8_t* out, int64_t size) { return audio->read(offset, out, size, *cancel); });
            // Its pictures a part at a time: each quality the page goes to is one.
            auto parts = std::make_shared<web::MediaStream::Parts>();
            decoder->setStreamNext([stream, cancel, parts](double t) -> fbx::xkit::VideoDecoder::Source { return stream->nextPart(t, cancel, parts); });
            // Sought: read again from where it's sought to (the page appends what's there).
            decoder->setStreamSeek(
                [stream, cancel, parts](double t) -> fbx::xkit::VideoDecoder::Source { return stream->partFrom(t, cancel, parts); },
                audio ? fbx::xkit::VideoDecoder::SeekSource([audio, cancel](double t) -> fbx::xkit::VideoDecoder::Source { return audio->readerFrom(t, cancel); })
                      : nullptr);
            const bool opened = decoder->open(stream->firstPart(cancel, parts),
                                              -1, stream->video() ? "media.mp4" : "media.m4a");
            if (std::getenv("XWEB_DEBUG_IMAGES"))
                std::fprintf(stderr, "[video] MediaSource %s: %s (%ux%u)%s\n", stream->mime().c_str(), opened ? "playing" : "FAILED", decoder->width(), decoder->height(),
                             audio ? (decoder->hasAudio() ? ", sound apart" : ", sound apart FAILED") : "");
            videoOpened(weak, v, n, decoder, opened, failed);
        });
    }

    // A new frame: shown as the video's picture, drawn again (not laid out); now and then
    // "timeupdate".
    // The decoder's newest picture, in the page from now on (false: it's there already).
    bool nextPicture(Page& p, VideoPlayer& v, const web::Node* n) {
        auto image = std::make_shared<LoadedImage>();
        image->readable = v.readable;
        if (!v.decoder->frame(v.version, image->pixels, image->width, image->height)) return false;
        if (v.shown_w && (image->width != v.shown_w || image->height != v.shown_h)) v.resized = true;
        v.shown_w = image->width;
        v.shown_h = image->height;
        image->id = nextImageId();
        std::shared_ptr<LoadedImage>& last = node_->picturesOf(&p)->images[web::videoSource(n)];
        if (last) retireImageId(last->id);
        last = std::move(image);
        // XWEB_DEBUG_IMAGES=1: the pictures taken each second, and how many of them over a running script.
        static const bool debug = std::getenv("XWEB_DEBUG_IMAGES") != nullptr;
        if (debug) {
            static auto since = std::chrono::steady_clock::now();
            static int taken = 0, early = 0;
            ++taken;
            if (looking_meanwhile_) ++early;
            if (const auto now = std::chrono::steady_clock::now(); now - since >= std::chrono::seconds(1)) {
                std::fprintf(stderr, "[video] %d pictures in %.1f s (%d over a running script)\n", taken, std::chrono::duration<double>(now - since).count(), early);
                since = now;
                taken = early = 0;
            }
        }
        return true;
    }
    bool looking_meanwhile_ = false;
    void videoFrame(const std::weak_ptr<Page>& weak, const std::weak_ptr<VideoPlayer>& wv, const web::Node* n) {
        std::shared_ptr<Page> p = weak.lock();
        std::shared_ptr<VideoPlayer> v = wv.lock();
        if (!p || !v || !v->decoder) return;
        v->frame_due = false;
        const bool sound_only = v->decoder->width() == 0;
        const bool fresh = !sound_only && nextPicture(*p, *v, n);
        if (!std::exchange(v->shown_early, false) && !fresh && !sound_only) return;
        // (Not a silent one beside the text, an advertisement going round and round.)
        if (!sound_only && !hidden_ && v->decoder->playing() && ((!v->muted && v->sound_allowed) || XApplication::isFullscreen())) watched();
        if (fresh && node_->picturesOf(p.get()) == node_->page()) {
            node_->repaint();
            XApplication::post([] {});   // (the loop comes round to draw it)
        }
        if (std::exchange(v->resized, false) && p->script) {
            p->script->mediaEvent(const_cast<web::Node*>(n), "resize");
            if (dirtied(p)) node_->scriptChanged();
        }
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (p->script && v->decoder->playing() && now - v->time_said >= 0.25) {
            v->time_said = now;
            p->script->mediaEvent(const_cast<web::Node*>(n), "timeupdate");
            if (dirtied(p)) node_->scriptChanged();
        }
    }

    // A click's default action, for element.click() and the like: follow a link, tick a
    // box, send a form.
    // A click on a <details>'s summary opens or closes it.
    bool toggleDetails(web::Node* target) {
        Page* page = node_->page();
        web::Node* details = page ? web::detailsToggledBy(target) : nullptr;
        if (!details) return false;
        if (page->script) {
            page->script->toggle(details);
            (void)dirtied(page);
        } else if (details->attr("open")) {
            std::erase_if(details->attrs, [](const web::Attribute& a) { return a.name == "open"; });
        } else {
            details->attrs.push_back({"open", ""});
        }
        node_->invalidate();
        return true;
    }

    // An <input type=file> pressed: the desktop asks which file, and hands over that one only.
    // For a page's script, only just after the person did something in it; and once for each
    // time they did (a label's press is its button's too).
    void chooseFile(const std::shared_ptr<Page>& page, const web::Node* n) {
        auto* bus = XApplication::getBus();
        if (!bus || !page || web::isDisabled(n) || std::chrono::steady_clock::now() - g_last_activation > std::chrono::seconds(5)) return;
        g_last_activation = {};
        const bool several = n->attr("multiple") != nullptr;
        const auto got = [this, n, mine = ++choosing_file_, weak = std::weak_ptr<Page>(page)](std::vector<XFileDialog::Picked> p) {
            if (p.empty() || p.front().cancelled) return;
            // (Read beside the window's own work: a large one from a slow disk takes a while.)
            fbx::aside([this, n, mine, weak, p = std::make_shared<std::vector<XFileDialog::Picked>>(std::move(p))] {
                auto files = std::make_shared<std::vector<web::ChosenFile>>();
                std::string why;
                size_t bytes = 0;
                for (const XFileDialog::Picked& one : *p) {
                    if (why = readChosen(one, files->emplace_back()); !why.empty()) break;
                    if ((bytes += files->back().bytes->size()) > size_t{kMostSent}) {
                        why = fbx::xkit::trf("Those files are too large together: up to {0} MB can be sent.", {std::to_string(kMostSent >> 20)});
                        break;
                    }
                }
                XApplication::post([this, n, mine, weak, files, why] {
                    if (mine != choosing_file_) return;              // (another asked for since)
                    if (!why.empty()) Toast::show(why, 6000);
                    else filesChosen(weak.lock(), n, std::move(*files));
                });
            });
        };
        const std::string* accept = n->attr("accept");
        const std::string kinds = accept ? kindsAsked(*accept) : std::string{};
        if (several) XFileDialog::pickSeveral(*bus, fbx::xkit::tr("Choose Files"), "", kinds, got);
        else XFileDialog::pickToOpen(*bus, fbx::xkit::tr("Choose File"), "", kinds, [got](XFileDialog::Picked p) {
            std::vector<XFileDialog::Picked> one;
            one.push_back(std::move(p));
            got(std::move(one));
        });
    }
    // An `accept` as the desktop's chooser takes it: a long one by its kinds' families
    // ("image/*"); one that still doesn't fit asks for any file.
    static std::string kindsAsked(const std::string& accept) {
        constexpr size_t kFits = sizeof(fbx::shared::FileChooserRequest::filter_mime_) - 1;
        std::string all, families;
        std::istringstream in(lowerCase(accept));
        for (std::string one; std::getline(in, one, ',');) {
            std::erase_if(one, [](char c) { return static_cast<unsigned char>(c) <= ' '; });
            if (one.empty()) continue;
            all += (all.empty() ? "" : ",") + one;
            if (const size_t slash = one.find('/'); slash != std::string::npos) one = one.substr(0, slash) + "/*";
            if (("," + families + ",").find("," + one + ",") == std::string::npos) families += (families.empty() ? "" : ",") + one;
        }
        return all.size() <= kFits ? all : families.size() <= kFits ? families : std::string{};
    }
    static constexpr off_t kMostSent = 30 << 20;   // (what may be sent at once is 32 MB)
    uint64_t choosing_file_ = 0;   // the latest time one was asked for

    // An <input type=color> pressed: a window to choose in. The page sees each colour as it's
    // tried (`input`), and hears `change` once it's chosen; Cancel puts back the one it had.
    void chooseColour(const std::shared_ptr<Page>& page, const web::Node* n) {
        if (!page || choosing_colour_ || web::isDisabled(n) || std::chrono::steady_clock::now() - g_last_activation > std::chrono::seconds(5)) return;
        g_last_activation = {};
        struct Choice {
            std::array<float, 3> hsv{};   // 0-360, 0-100, 0-100
            std::string now, was;
            std::shared_ptr<TextWidget> code, amounts[3];
            std::shared_ptr<FlexRow> sample;
            std::shared_ptr<SliderWidget> sliders[3];
            uint64_t window = 0;
            bool chosen = false;
        };
        auto c = std::make_shared<Choice>();
        c->was = c->now = page->forms.value(n);
        const auto rgbOf = [](const std::string& s) {
            const auto part = [&](size_t at) { return s.size() == 7 ? static_cast<float>(std::strtoul(s.substr(at, 2).c_str(), nullptr, 16)) / 255.0f : 0.0f; };
            return std::array<float, 3>{part(1), part(3), part(5)};
        };
        const auto hsvOf = [rgbOf](const std::string& s) {
            const auto [r, g, b] = rgbOf(s);
            const float most = std::max({r, g, b}), range = most - std::min({r, g, b});
            float h = 0;
            if (range > 0) h = most == r ? (g - b) / range : most == g ? (b - r) / range + 2 : (r - g) / range + 4;
            return std::array<float, 3>{h < 0 ? h * 60 + 360 : h * 60, most > 0 ? range / most * 100 : 0.0f, most * 100};
        };
        const auto codeOf = [](const std::array<float, 3>& hsv) {
            const float v = hsv[2] / 100, s = hsv[1] / 100;
            const auto part = [&](float k) {
                const float at = std::fmod(k + hsv[0] / 60, 6.0f);
                return static_cast<int>(std::lround(255 * (v - v * s * std::clamp(std::min(at, 4 - at), 0.0f, 1.0f))));
            };
            char out[8];
            std::snprintf(out, sizeof(out), "#%02x%02x%02x", part(5), part(3), part(1));
            return std::string(out);
        };
        const auto colourOf = [rgbOf](const std::string& s) {
            const auto [r, g, b] = rgbOf(s);
            return Color{r, g, b, 1.0f};
        };
        const auto show = [c, colourOf] {
            c->sample->setBackgroundColor(colourOf(c->now));
            c->code->setText(c->now);
            for (size_t i = 0; i < 3; ++i) c->amounts[i]->setText(std::to_string(std::lround(c->hsv[i])) + (i == 0 ? "°" : "%"));
        };
        const auto give = [this, n, weak = std::weak_ptr<Page>(page)](const std::string& colour, bool chosen) {
            const std::shared_ptr<Page> in = weak.lock();
            if (!in) return;
            const bool other = in->forms.value(n) != colour;
            in->forms.setValue(n, colour);
            if (in->script) {
                if (other) in->script->input(const_cast<web::Node*>(n));
                if (chosen) in->script->change(const_cast<web::Node*>(n));
                (void)dirtied(in.get());
            }
            node_->invalidate();
        };
        const auto tried = [c, show, give](const std::string& colour) {
            if (colour == c->now) return;
            c->now = colour;
            give(colour, false);
        };
        const auto column = [](const std::string& text, float width) {
            auto t = std::make_shared<TextWidget>(text, textSize(TextRole::Caption));
            t->setFixedSize(width * std::max(1.0f, textScale()), 0);
            return t;
        };
        auto card = std::make_shared<FlexColumn>();
        card->setFixedSize(340.0f * std::max(1.0f, textScale()), 0);
        card->setGap(12.0f);
        card->setPadding(20.0f);
        card->setBackgroundColor(ThemeRole::SurfaceRaised);
        card->setRaised(true);
        card->setBorderRadius(radius::card);
        card->setCrossAxisAlignment(CrossAxisAlignment::Stretch);
        card->addChild(std::make_shared<TextWidget>(tr("Choose a colour"), textSize(TextRole::Title)));
        c->sample = std::make_shared<FlexRow>();
        c->sample->setFixedSize(0, 48);
        c->sample->setBorderRadius(radius::control);
        c->sample->setMainAxisAlignment(MainAxisAlignment::Center);
        c->sample->setCrossAxisAlignment(CrossAxisAlignment::Center);
        c->code = std::make_shared<TextWidget>(c->now, textSize(TextRole::Body));   // (white or black, whichever reads on it)
        c->sample->addChild(c->code);
        card->addChild(c->sample);
        // Ready-made ones.
        for (const auto& line : {std::array{"#000000", "#5f6368", "#9aa0a6", "#dadce0", "#ffffff", "#795548", "#a1662f", "#f5deb3"},
                                 std::array{"#e53935", "#fb8c00", "#fdd835", "#43a047", "#00acc1", "#1e88e5", "#5e35b1", "#d81b60"}}) {
            auto row = std::make_shared<FlexRow>();
            row->setMainAxisAlignment(MainAxisAlignment::SpaceBetween);
            for (const char* colour : line) {
                auto dot = std::make_shared<FlexRow>();
                dot->setFixedSize(26, 26);
                dot->setBackgroundColor(colourOf(colour));
                dot->setBorderRadius(radius::pill(26));
                auto edge = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{dot});   // (or white isn't seen)
                edge->setFixedSize(28, 28);
                edge->setBackgroundColor(ThemeRole::Border);
                edge->setBorderRadius(radius::pill(28));
                edge->setMainAxisAlignment(MainAxisAlignment::Center);
                edge->setCrossAxisAlignment(CrossAxisAlignment::Center);
                auto button = std::make_shared<ButtonWidget>(edge, [c, colour = std::string(colour), hsvOf, tried, show] {
                    c->hsv = hsvOf(colour);
                    for (size_t i = 0; i < 3; ++i) c->sliders[i]->setValue(c->hsv[i]);
                    tried(colour);
                    show();
                });
                button->setAccessibilityLabel(colour);
                row->addChild(button);
            }
            card->addChild(row);
        }
        c->hsv = hsvOf(c->now);
        const std::string names[3] = {tr("Hue"), tr("Saturation"), tr("Brightness")};
        for (size_t i = 0; i < 3; ++i) {
            c->amounts[i] = column("", 40);
            c->sliders[i] = std::make_shared<SliderWidget>(c->hsv[i], 0.0f, i == 0 ? 360.0f : 100.0f, [c, i, codeOf, tried, show](float v) {
                c->hsv[i] = v;
                tried(codeOf(c->hsv));
                show();
            });
            c->sliders[i]->setFlexGrow(1.0f);
            c->sliders[i]->setAccessibilityLabel(names[i]);
            auto row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{column(names[i], 70), c->sliders[i], c->amounts[i]});
            row->setGap(8.0f);
            row->setCrossAxisAlignment(CrossAxisAlignment::Center);
            card->addChild(row);
        }
        show();
        const auto close = [c](bool chosen) {
            c->chosen = chosen;
            OverlayManager::instance().dismiss(c->window);
        };
        auto cancel = std::make_shared<ButtonWidget>(tr("Cancel"), [close] { close(false); });
        auto ok = std::make_shared<ButtonWidget>(tr("OK"), [close] { close(true); });
        cancel->setFontSize(textSize(TextRole::Body));
        ok->setFontSize(textSize(TextRole::Body));
        ok->setColor(ThemeRole::Accent);
        auto buttons = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{cancel, ok});
        buttons->setGap(8.0f);
        buttons->setMainAxisAlignment(MainAxisAlignment::End);
        card->addChild(buttons);
        OverlaySpec spec;
        spec.content = card;
        spec.centered = true;
        spec.modal = true;
        spec.escapes = true;
        spec.on_dismiss = [this, c, give] {
            choosing_colour_ = false;
            if (!c->chosen) give(c->was, false);
            else if (c->now != c->was) give(c->now, true);
        };
        choosing_colour_ = true;
        c->window = OverlayManager::instance().show(std::move(spec));
        XApplication::requestFrame();
    }
    bool choosing_colour_ = false;
    // The file picked, all of it: "" or why not. On any thread.
    static std::string readChosen(const XFileDialog::Picked& p, web::ChosenFile& f) {
        constexpr off_t kMost = kMostSent;
        f.name = p.path.substr(p.path.rfind('/') + 1);
        struct stat st{};
        const auto cant = [&](const std::string& why) { return fbx::xkit::trf("Couldn't open {0}: {1}", {f.name, why}); };
        if (!p.fd) return cant(p.error);
        if (::fstat(p.fd.get(), &st) != 0) return cant(std::strerror(errno));
        if (!S_ISREG(st.st_mode)) return cant(std::strerror(EINVAL));
        if (st.st_size > kMost) return fbx::xkit::trf("{0} is too large: files up to {1} MB can be sent.", {f.name, std::to_string(kMost >> 20)});
        std::string bytes(static_cast<size_t>(st.st_size), '\0');
        for (size_t at = 0; at < bytes.size();) {
            const ssize_t got = ::pread(p.fd.get(), bytes.data() + at, bytes.size() - at, static_cast<off_t>(at));
            if (got < 0 && errno == EINTR) continue;
            if (got < 0) return cant(std::strerror(errno));
            if (got == 0) bytes.resize(at);                          // (cut short meanwhile)
            at += static_cast<size_t>(got);
        }
        f.type = typeOfFile(f.name);
        f.modified_ms = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000 + st.st_mtim.tv_nsec / 1000000;
        f.bytes = std::make_shared<const std::string>(std::move(bytes));
        return {};
    }
    void filesChosen(const std::shared_ptr<Page>& page, const web::Node* n, std::vector<web::ChosenFile> files) {
        const auto frames = node_->framePages();
        const bool here = page && (page == node_->sharedPage() || std::ranges::any_of(frames, [&](const auto& x) { return x.second == page; }));
        if (!here || web::controlKind(n) != web::ControlKind::File) return;   // (gone on meanwhile)
        page->forms.setFiles(n, std::move(files));
        if (page->script) {
            page->script->input(const_cast<web::Node*>(n));
            page->script->change(const_cast<web::Node*>(n));
            (void)dirtied(page);
        }
        ++page->changes;
        node_->invalidate();
        XApplication::requestFrame();
    }
    // By its name, as browsers tell (nothing: not known).
    static std::string typeOfFile(const std::string& name) {
        static const std::unordered_map<std::string, std::string> kTypes{
            {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"}, {"png", "image/png"}, {"gif", "image/gif"}, {"webp", "image/webp"}, {"svg", "image/svg+xml"},
            {"bmp", "image/bmp"}, {"avif", "image/avif"}, {"heic", "image/heic"}, {"tif", "image/tiff"}, {"tiff", "image/tiff"}, {"ico", "image/x-icon"},
            {"mp4", "video/mp4"}, {"m4v", "video/mp4"}, {"webm", "video/webm"}, {"mov", "video/quicktime"}, {"mkv", "video/x-matroska"}, {"avi", "video/x-msvideo"},
            {"mp3", "audio/mpeg"}, {"m4a", "audio/mp4"}, {"ogg", "audio/ogg"}, {"opus", "audio/ogg"}, {"flac", "audio/flac"}, {"wav", "audio/wav"},
            {"pdf", "application/pdf"}, {"txt", "text/plain"}, {"log", "text/plain"}, {"md", "text/markdown"}, {"csv", "text/csv"}, {"html", "text/html"}, {"htm", "text/html"},
            {"css", "text/css"}, {"js", "text/javascript"}, {"json", "application/json"}, {"xml", "text/xml"}, {"ics", "text/calendar"}, {"vcf", "text/vcard"},
            {"zip", "application/zip"}, {"gz", "application/gzip"}, {"7z", "application/x-7z-compressed"}, {"tar", "application/x-tar"},
            {"doc", "application/msword"}, {"xls", "application/vnd.ms-excel"}, {"ppt", "application/vnd.ms-powerpoint"},
            {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"}, {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
            {"pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"}, {"hwp", "application/x-hwp"}, {"hwpx", "application/hwp+zip"}};
        const size_t dot = name.rfind('.');
        if (dot == std::string::npos) return {};
        const auto it = kTypes.find(lowerCase(name.substr(dot + 1)));
        return it == kTypes.end() ? std::string{} : it->second;
    }

    void activateNode(const web::Node* n) {
        Page* page = node_->page();
        if (!page) return;
        if (toggleDetails(const_cast<web::Node*>(n))) return;
        for (const web::Node* a = n; a; a = a->parent)
            if (a->isHtml("a"))
                if (const std::string* href = a->attr("href")) {
                    const std::string h = *href;
                    XApplication::post([this, h] { follow(h); });
                    return;
                }
        switch (web::controlKind(n)) {
            case web::ControlKind::File: chooseFile(node_->sharedPage(), n); break;   // (a page's own "Upload" button)
            case web::ControlKind::Color: chooseColour(node_->sharedPage(), n); break;
            case web::ControlKind::Submit:
            case web::ControlKind::Image:
                if (const web::Node* form = web::formOwner(n)) {
                    if (page->script && !page->script->submit(const_cast<web::Node*>(form), const_cast<web::Node*>(n))) return;
                    if (auto sub = web::submitForm(form, n, page->forms, page->base, page->charset)) XApplication::post([this, sub = std::move(*sub)] { submit(sub); });
                }
                break;
            default: break;
        }
    }

    void loadImages(const std::shared_ptr<Page>& page, std::vector<std::string> sources, uint64_t mine, bool from_script = false) {
        static const bool no_images = std::getenv("XWEB_NO_IMAGES") != nullptr;   // for telling what images do
        if (no_images) return;
        std::erase_if(sources, [&](const std::string& url) {
            return page->requested.size() >= kMaxImages || !page->requested.insert(url).second;
        });
        if (sources.empty()) return;
        std::vector<Page::ImageJob> jobs;
        for (const std::string& url : sources) {
            Page::ImageJob& job = jobs.emplace_back();
            job.url = url;
            Resource r;
            if (url.starts_with("blob:") && page->script && page->script->blobBytes(url, r.body, r.content_type)) {
                r.ok = true;
                r.http_status = 200;
                r.final_url = url;
                job.blob = std::move(r);
            }
        }
        // Those wanted by an <img crossorigin> in the page, when there's another site's here.
        // (A script's asking says which it is, each time.)
        if (!from_script && page->doc && std::any_of(sources.begin(), sources.end(), [&](const std::string& url) { return !sameOrigin(page->url, url); })) {
            const auto [view_w, view_h] = pageViewport();
            const web::css::MediaContext viewport{view_w, view_h};
            std::vector<const web::Node*> todo{page->doc->root()};
            while (!todo.empty()) {
                const web::Node* n = todo.back();
                todo.pop_back();
                if (n->isHtml("img") && n->attr("crossorigin"))
                    if (const auto src = web::imageSourceOf(n, viewport)) page->cors_images.insert(web::resolveUrl(page->base, *src));
                todo.insert(todo.end(), n->children.begin(), n->children.end());
            }
        }
        std::lock_guard<std::mutex> queue_lock(page->image_mutex);
        for (Page::ImageJob& job : jobs) {
            job.cors = page->cors_images.count(job.url) > 0;
            page->image_queue.push_back(std::move(job));
        }
        for (; page->image_workers < std::min(kImageWorkers, page->image_queue.size()); ++page->image_workers) {
            fbx::aside([this, page, mine] {
                while (true) {
                    Page::ImageJob job;
                    {
                        std::lock_guard<std::mutex> lock(page->image_mutex);
                        if (generation_.load() != mine || page->image_queue.empty()) {
                            --page->image_workers;
                            return;
                        }
                        // One on the screen first, if there's one waiting.
                        auto it = page->image_queue.begin();
                        {
                            std::lock_guard<std::mutex> shown_lock(page->shown_mutex);
                            if (!page->shown_images.empty())
                                it = std::find_if(page->image_queue.begin(), page->image_queue.end(),
                                                  [&](const Page::ImageJob& j) { return page->shown_images.count(j.url) > 0; });
                        }
                        if (it == page->image_queue.end()) it = page->image_queue.begin();
                        job = std::move(*it);
                        page->image_queue.erase(it);
                    }
                    const std::string& url = job.url;
                    // XWEB_DEBUG_IMAGES=1: what each image came to, for finding why one's missing.
                    static const bool debug = std::getenv("XWEB_DEBUG_IMAGES") != nullptr;
                    if (debug) std::fprintf(stderr, "[image] fetching %s\n", url.c_str());
                    const auto asked = std::chrono::steady_clock::now();
                    auto entered = asked;
                    Resource got;
                    bool readable = url.starts_with("data:") || url.starts_with("blob:");
                    if (job.blob) {
                        got = std::move(*job.blob);
                    } else if (url.starts_with("blob:")) {
                        got.error = "no such blob";
                    } else {
                        if (!NetGate::get().enterImage([&] { return generation_.load() == mine; }, [&] { return page->shown(url); })) continue;   // (the page went)
                        entered = std::chrono::steady_clock::now();
                        if (job.cors && !sameOrigin(page->url, url)) got = loadCors(page->url, url, readable);
                        else got = load(url, web::sameSite(page->url, url), referrerFor(page->url, url));
                        NetGate::get().leaveImage();
                        readable = readable || (sameOrigin(page->url, url) && sameOrigin(page->url, got.final_url));
                    }
                    if (debug) {
                        using ms = std::chrono::milliseconds;
                        std::fprintf(stderr, "[image] %s: waited %lld ms for its turn, fetched in %lld ms\n", url.c_str(),
                                     static_cast<long long>(std::chrono::duration_cast<ms>(entered - asked).count()),
                                     static_cast<long long>(std::chrono::duration_cast<ms>(std::chrono::steady_clock::now() - entered).count()));
                    }
                    // Said to the page's scripts, as an "error" at its <img>s.
                    const auto failed = [this, page, url, mine] {
                        XApplication::post([this, page, url, mine] {
                            if (generation_.load() != mine) return;
                            page->failed_images.insert(url);
                            content_wanted_ = true;   // now its alt text shows
                            if (page->script) {
                                page->script->imageLoaded(url, false);
                                (void)dirtied(page);
                            }
                        });
                    };
                    if (!got.ok || got.http_status >= 400) {
                        if (debug)
                            std::fprintf(stderr, "[image] %s: not loaded (status %d, referrer %s: %s)\n", url.c_str(), got.http_status,
                                         referrerFor(page->url, url).c_str(), got.error.c_str());
                        failed();
                        continue;
                    }
                    auto decoded = decodeImage(url, got.body, got.content_type);
                    if (debug)
                        std::fprintf(stderr, "[image] %s: %zu bytes %s, %s\n", url.c_str(), got.body.size(), got.content_type.c_str(),
                                     decoded ? (std::to_string(decoded->width) + "x" + std::to_string(decoded->height)).c_str() : "not decoded");
                    if (!decoded) {
                        failed();
                        continue;
                    }
                    auto image = std::make_shared<LoadedImage>(std::move(*decoded));
                    image->readable = readable;
                    XApplication::post([this, page, url, image, mine, asked_cors = job.cors] {
                        if (generation_.load() != mine) return;
                        // (Asked for again since, so as to be read: that one's waited for.)
                        if (!asked_cors && page->cors_images.count(url)) return;
                        const uint64_t pixels = static_cast<uint64_t>(image->width) * image->height;
                        if (page->pixels + pixels > kMaxPagePixels) {
                            if (std::getenv("XWEB_DEBUG_IMAGES")) std::fprintf(stderr, "[image] %s: over the page's pixel budget\n", url.c_str());
                            page->failed_images.insert(url);   // not coming: its alt text, then
                            content_wanted_ = true;
                            return;
                        }
                        page->pixels += pixels;
                        page->images[url] = image;
                        content_wanted_ = true;
                        // "load" at its <img>s: pages hide placeholders, start fades, measure.
                        if (page->script) {
                            page->script->imageLoaded(url, true);
                            (void)dirtied(page);
                        }
                    });
                }
            });
        }
    }

    // In the background, text showing in another font until they come. A face has its
    // sources tried in order, until one really is a font.
    void loadFonts(const std::shared_ptr<Page>& page, std::vector<web::WebFontFace> faces) {
        const uint64_t mine = generation_.load();
        struct Work {
            std::mutex mutex;
            std::deque<std::vector<std::string>> queue;
        };
        auto work = std::make_shared<Work>();
        static const bool debug = std::getenv("XWEB_DEBUG_FONTS") != nullptr;
        for (web::WebFontFace& f : faces) {
            const bool have = std::any_of(f.sources.begin(), f.sources.end(), [](const std::string& s) { return web::haveWebFontData(s); });
            if (debug) std::fprintf(stderr, "[font] wanted %s %d%s: %s\n", f.family.c_str(), f.weight_min, f.italic ? " italic" : "", have ? "here" : f.sources.empty() ? "no source" : f.sources[0].c_str());
            // (Each once: one that can't be had isn't asked for at every layout.)
            if (!have && !f.sources.empty() && page->fonts_asked.size() < kMaxPageFonts && page->fonts_asked.insert(f.sources.front()).second)
                work->queue.push_back(std::move(f.sources));
        }
        if (work->queue.empty()) return;
        for (size_t i = 0; i < kFontWorkers; ++i) {
            fbx::aside([this, page, work, mine] {
                while (generation_.load() == mine) {
                    std::vector<std::string> sources;
                    {
                        std::lock_guard<std::mutex> lock(work->mutex);
                        if (work->queue.empty()) return;
                        sources = std::move(work->queue.front());
                        work->queue.pop_front();
                    }
                    for (const std::string& url : sources) {
                        NetGate::get().enterFont();
                        Resource got = load(url, web::sameSite(page->url, url), referrerFor(page->url, url));
                        NetGate::get().leaveFont();
                        if (debug) std::fprintf(stderr, "[font] %s: %s status %u, %zu bytes\n", url.c_str(), got.ok ? "ok" : got.error.c_str(), got.http_status, got.body.size());
                        if (!got.ok || got.http_status >= 400) continue;
                        auto bytes = std::make_shared<const std::string>(std::move(got.body));
                        if (!web::webFontUsable(bytes)) {
                            if (debug) std::fprintf(stderr, "[font] %s: not a font we can use\n", url.c_str());
                            continue;
                        }
                        XApplication::post([this, url, bytes, mine] {
                            fonts_here_.push_back({url, bytes, mine});
                        });
                        break;
                    }
                }
            });
        }
    }

    std::shared_ptr<RenderWebPage> node_;
    std::shared_ptr<TextInputWidget> address_;
    std::vector<Entry> history_;
    size_t index_ = 0;
    std::string shown_title_;   // (followTitle's last)
    std::vector<std::pair<std::string, float>> site_zooms_;   // each site's zoom, the latest first
    bool zooms_loaded_ = false;
    float default_zoom_ = 1.0f;
    // Naver unless another's picked: Google's search answers this engine with a check
    // for robots (its page's script test isn't passed yet), so searching from the
    // address field wouldn't work at all with it.
    std::string engine_ = "naver";
    bool ask_where_ = false;
    std::string home_page_;     // none: the New tab page
    bool start_home_ = false;   // starts with the home page, not a New tab
    bool start_known_ = false;  // that's been read
    std::function<void()> once_start_known_;
    std::optional<std::string> zoom_site_shown_;   // the site whose zoom is shown
    std::string site_url_;            // the first page's: this process's site
    bool handing_off_ = false;
    int bounces_ = 0;                 // redirects to another site, process to process
    bool keep_bounces_ = false;       // the next navigate() is the one handed over
    std::atomic<uint64_t> generation_{0};
    std::string pending_fragment_;
    struct Font {
        std::string url;
        std::shared_ptr<const std::string> bytes;
        uint64_t whose;   // the page it's for (generation_)
    };
    std::vector<Font> fonts_here_;   // web fonts come, not in use yet
    bool relayout_wanted_ = false, content_wanted_ = false;   // (the latter: with the styles as they are)
    std::chrono::steady_clock::time_point last_relayout_{};
};


// ── The tabs ──────────────────────────────────────────────────────────────────
// The window's title bar, as Windows 11's browsers have it: the tabs of its group (each
// a process of its own, the compositor's to keep together), the one shown lighter and
// joined to the toolbar under it, a close sign on each, and a new tab's button after
// the last. What's left at the right is to move the window by, and its buttons'.
struct TabStrip {
    std::vector<std::string> titles{fbx::xkit::tr("Web")};
    std::vector<uint32_t> ids{0};   // each one's, to close it by (0: not known yet)
    size_t shown = 0;           // this process's own tab: the one in front
    int hover = -1;             // under the pointer: a tab, or kAdd
    bool hover_close = false;   // ... its close sign
    int pressed = -1;
    float reserve = 0;          // at the right: the window's buttons and room to drag by
    std::function<void(size_t)> close;
    std::function<void()> add;
    std::function<void(size_t from, size_t to)> move;   // a tab dragged along the row
    std::function<void(size_t, float x, float y)> menu;  // the right button on a tab: its menu, there (in the window)
    bool dragged = false;                               // (the press became a drag: no click)
    static constexpr int kAdd = -2;

    static constexpr float kTop = 7, kRadius = 8, kMinWidth = 76, kMaxWidth = 240, kAddSize = 30, kLeft = 6;
    static constexpr float kClose = 18, kFont = 12.5f;

    // Where each tab goes (its left and width) and the new tab's button, for `width`.
    struct Place {
        std::vector<std::pair<float, float>> tabs;
        float add_x = 0;
    };
    [[nodiscard]] Place place(float width) const {
        Place p;
        const float room = std::max(0.0f, width - reserve - kLeft - kAddSize - 8);
        const float each = titles.empty() ? kMaxWidth : std::clamp(room / static_cast<float>(titles.size()), kMinWidth, kMaxWidth);
        float x = kLeft;
        for (size_t i = 0; i < titles.size(); ++i, x += each) p.tabs.emplace_back(x, each);
        p.add_x = x + 4;
        return p;
    }
    [[nodiscard]] bool closeShown(size_t i, float w) const {
        return i == shown || static_cast<int>(i) == hover || w >= 120;
    }
};

// Colours, from the theme's roles (sdk/xkit docs/DESIGN.md): the strip the window's
// background, the shown tab and the toolbar a surface on it, as in Windows 11.
struct TabColours {
    Color strip, shown, hover, text, dim, line, accent;
};
static TabColours tabColours() {
    const Theme& th = ThemeManager::getInstance().getCurrentTheme();
    const auto mix = [](Color a, Color b, float f) {
        return Color{a.r + (b.r - a.r) * f, a.g + (b.g - a.g) * f, a.b + (b.b - a.b) * f, 1};
    };
    return {th.background, th.surface, mix(th.background, th.surface, 0.5f), th.text, th.textSecondary, th.border, th.accent};
}

static Color newTabGround() { return tabColours().shown; }

// A tab's or the new tab button's ground: a control (a hand over it), so clicks there
// aren't the window's to move it by.
class RenderTabHit : public RenderNode {
public:
    RenderTabHit() { setCursor(CursorShape::Pointer); }
    [[nodiscard]] Size performLayout(const Constraints& c) noexcept override { return c.clamp({c.max_width_, c.max_height_}); }
    void paintSelf(fbx::xrender::DisplayList&, Offset) noexcept override {}
};

class RenderTabStrip : public RenderNode {
public:
    explicit RenderTabStrip(std::shared_ptr<TabStrip> s) : s_(std::move(s)) {}

    [[nodiscard]] Size performLayout(const Constraints& c) noexcept override {
        const float w = c.max_width_ < 50000.0f ? c.max_width_ : std::max(c.min_width_, 800.0f);
        const TabStrip::Place p = s_->place(w);
        while (children().size() < p.tabs.size() + 1) addChild(std::make_shared<RenderTabHit>());
        while (children_.size() > p.tabs.size() + 1) children_.pop_back();
        for (size_t i = 0; i < p.tabs.size(); ++i) {
            children()[i]->setOffset({p.tabs[i].first, TabStrip::kTop});
            (void)children()[i]->layout(Constraints::tight({p.tabs[i].second, kTabRowHeight - TabStrip::kTop}));
        }
        children().back()->setOffset({p.add_x, (kTabRowHeight - TabStrip::kAddSize) / 2 + 2});
        (void)children().back()->layout(Constraints::tight({TabStrip::kAddSize, TabStrip::kAddSize}));
        return c.clamp({w, kTabRowHeight});
    }

    void paintSelf(fbx::xrender::DisplayList& dl, Offset at) noexcept override {
        const TabColours c = tabColours();
        rect(dl, at.x_, at.y_, size_.width_, size_.height_, c.strip, 0);
        const TabStrip::Place p = s_->place(size_.width_);
        for (size_t i = 0; i < p.tabs.size(); ++i) {
            const auto [x0, w] = p.tabs[i];
            const float x = at.x_ + x0, y = at.y_ + TabStrip::kTop, h = kTabRowHeight - TabStrip::kTop;
            const bool shown = i == s_->shown, hover = static_cast<int>(i) == s_->hover;
            if (shown || hover) {
                // Rounded at the top; the bottom's corners go under the toolbar (shown) or
                // are covered here (hover).
                rect(dl, x, y, w, h + TabStrip::kRadius, shown ? c.shown : c.hover, TabStrip::kRadius);
                if (!shown) rect(dl, x, y + h, w, TabStrip::kRadius, c.strip, 0);
            } else if (i + 1 < p.tabs.size() && i + 1 != s_->shown && static_cast<int>(i + 1) != s_->hover) {
                rect(dl, x + w - 0.5f, y + 8, 1, h - 16, c.line, 0);   // between two plain ones
            }
            const bool close = s_->closeShown(i, w);
            const bool loading = s_->titles[i] == "Loading...";
            float text_x = x + 12;
            if (loading) {   // a ring, open at the top right, before "Loading…"
                const float r = 6, cx = x + 12, cy = y + h / 2 - r - 1;
                rect(dl, cx, cy, 2 * r, 2 * r, c.accent, r);
                rect(dl, cx + 2, cy + 2, 2 * r - 4, 2 * r - 4, shown ? c.shown : hover ? c.hover : c.strip, r - 2);
                rect(dl, cx + r, cy, r, r, shown ? c.shown : hover ? c.hover : c.strip, 0);
                text_x += 2 * r + 7;
            }
            const float text_w = x + w - 12 - text_x - (close ? TabStrip::kClose + 4 : 0);
            text(dl, text_x, y + (h - TabStrip::kFont) / 2 - 1, fitted(loading ? fbx::xkit::tr("Loading\xE2\x80\xA6") : s_->titles[i], text_w), shown ? c.text : c.dim, shown ? 600 : 400);
            if (close) {
                const float cx = x + w - 10 - TabStrip::kClose, cy = y + (h - TabStrip::kClose) / 2;
                if (hover && s_->hover_close) rect(dl, cx, cy, TabStrip::kClose, TabStrip::kClose, c.line, 4);
                text(dl, cx + 4.5f, cy + 1.5f, "\xC3\x97", shown || hover ? c.text : c.dim, 400, 14);   // ×
            }
        }
        const float ax = at.x_ + p.add_x, ay = at.y_ + (kTabRowHeight - TabStrip::kAddSize) / 2 + 2;
        if (s_->hover == TabStrip::kAdd) rect(dl, ax, ay, TabStrip::kAddSize, TabStrip::kAddSize, c.hover, 6);
        text(dl, ax + 9, ay + 4, "+", c.text, 300, 20);
        // As drawn, told to the desktop: it takes the clicks that close one, so that a page
        // that's busy (this process is, then) can't keep its tab open.
        std::vector<XApplication::BarTab> bar;
        for (size_t i = 0; i < p.tabs.size() && i < s_->ids.size(); ++i) {
            if (s_->ids[i] == 0) continue;
            const auto [x0, w] = p.tabs[i];
            const float x = at.x_ + x0, cx = x + w - 10 - TabStrip::kClose;
            const bool cross = s_->closeShown(i, w);
            bar.push_back({s_->ids[i], x, x + w, cross ? cx - 2 : 0, cross ? cx + TabStrip::kClose + 2 : 0});
        }
        XApplication::setTitleBarTabs(std::move(bar));
    }

    // Which tab is at `x` (and whether on its close sign), or kAdd, or -1.
    [[nodiscard]] std::pair<int, bool> at(float x, float y) const {
        const TabStrip::Place p = s_->place(size_.width_);
        if (x >= p.add_x && x < p.add_x + TabStrip::kAddSize && y >= 0 && y < kTabRowHeight) return {TabStrip::kAdd, false};
        if (y < TabStrip::kTop) return {-1, false};
        for (size_t i = 0; i < p.tabs.size(); ++i) {
            const auto [x0, w] = p.tabs[i];
            if (x < x0 || x >= x0 + w) continue;
            const float cx = x0 + w - 10 - TabStrip::kClose;
            return {static_cast<int>(i), s_->closeShown(i, w) && x >= cx - 2 && x < cx + TabStrip::kClose + 2};
        }
        return {-1, false};
    }

private:
    static void rect(fbx::xrender::DisplayList& dl, float x, float y, float w, float h, const Color& c, float radius) {
        fbx::shared::RectData d{.x_ = x, .y_ = y, .width_ = w, .height_ = h, .r_ = c.r, .g_ = c.g, .b_ = c.b, .a_ = c.a,
                                .border_radius_ = radius, .shadow_blur_ = 0, .shadow_alpha_ = 0};
        dl.addCommand(fbx::shared::CommandType::DrawRect, {reinterpret_cast<const uint8_t*>(&d), sizeof(d)});
    }
    static void text(fbx::xrender::DisplayList& dl, float x, float y, const std::string& s, const Color& c, int weight, float size = TabStrip::kFont) {
        fbx::shared::TextData td{};
        td.x_ = x;
        td.y_ = y;
        td.font_size_ = size;
        td.r_ = c.r; td.g_ = c.g; td.b_ = c.b; td.a_ = c.a;
        td.string_length_ = static_cast<uint32_t>(s.size());
        td.font_weight_ = static_cast<uint16_t>(weight);
        std::vector<uint8_t> payload(sizeof(td) + s.size());
        std::memcpy(payload.data(), &td, sizeof(td));
        std::memcpy(payload.data() + sizeof(td), s.data(), s.size());
        dl.addCommand(fbx::shared::CommandType::DrawText, payload);
    }
    // As much of a title as fits in `w`, cut at a character with "…" after it.
    static std::string fitted(const std::string& s, float w) {
        const auto width = [](const std::string& x) { return fbx::xrender::FontManager::measureText(x, TabStrip::kFont); };
        if (w <= 0) return {};
        if (width(s) <= w) return s;
        std::string cut = s;
        while (!cut.empty()) {
            do cut.pop_back();
            while (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0x80);
            if (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0xC0) cut.pop_back();
            if (width(cut + "\xE2\x80\xA6") <= w) return cut + "\xE2\x80\xA6";
        }
        return {};
    }
    std::shared_ptr<TabStrip> s_;
};

class TabStripWidget : public Widget {
public:
    explicit TabStripWidget(std::shared_ptr<TabStrip> s) : s_(std::move(s)) {}
    [[nodiscard]] std::shared_ptr<Element> createElement() noexcept override;
    [[nodiscard]] const std::shared_ptr<TabStrip>& strip() const { return s_; }

private:
    std::shared_ptr<TabStrip> s_;
};

class TabStripElement : public Element {
public:
    TabStripElement(std::shared_ptr<Widget> widget, std::shared_ptr<TabStrip> s) : s_(s), node_(std::make_shared<RenderTabStrip>(s)) {
        widget_ = std::move(widget);
        renderNode_ = node_;
    }
    void mount(std::shared_ptr<Element> parent) noexcept override { parent_ = parent; }
    void update(std::shared_ptr<Widget> w) noexcept override { widget_ = std::move(w); }
    void unmount() noexcept override {}

    [[nodiscard]] bool handleEvent(const fbx::shared::InputMessage& event) noexcept override {
        using fbx::shared::InputEventType;
        if (event.type_ != InputEventType::MouseMove && event.type_ != InputEventType::MouseButton) return false;
        const Offset o = node_->getAbsoluteOffset();
        const float x = static_cast<float>(event.value_a_) - o.x_, y = static_cast<float>(event.value_b_) - o.y_;
        const bool inside = x >= 0 && y >= 0 && x < node_->getSize().width_ && y < node_->getSize().height_;
        const auto [tab, on_close] = inside ? node_->at(x, y) : std::pair<int, bool>{-1, false};
        if (tab != s_->hover || on_close != s_->hover_close) {
            s_->hover = tab;
            s_->hover_close = on_close;
            XApplication::requestFrame();
        }
        // A tab held down and the pointer over another: it goes there.
        if (event.type_ == InputEventType::MouseMove && s_->pressed >= 0 && tab >= 0 && tab != s_->pressed && s_->move) {
            s_->move(static_cast<size_t>(s_->pressed), static_cast<size_t>(tab));
            s_->pressed = tab;
            s_->dragged = true;
            XApplication::requestFrame();
            return true;
        }
        if (event.type_ == InputEventType::MouseMove || tab == -1) return inside && tab != -1;
        const bool down = event.char_value_ != 0;
        const uint32_t button = event.modifiers_ >> 16;
        constexpr uint32_t kLeftButton = 272, kRightButton = 273, kMiddleButton = 274;
        if (down) {
            s_->pressed = button == kLeftButton || button == kMiddleButton ? tab : -1;
            s_->dragged = false;
            return true;
        }
        if (button == kRightButton) {
            if (tab >= 0 && s_->menu) s_->menu(static_cast<size_t>(tab), static_cast<float>(event.value_a_), static_cast<float>(event.value_b_));
            return true;
        }
        const bool dragged = std::exchange(s_->dragged, false);
        const bool same = std::exchange(s_->pressed, -1) == tab;
        if (!same || dragged) return true;
        if (tab == TabStrip::kAdd) {
            if (button == kLeftButton && s_->add) s_->add();
        } else if (button == kMiddleButton || (button == kLeftButton && on_close)) {
            if (s_->close) s_->close(static_cast<size_t>(tab));
        }
        // (A click on a tab shows it: the desktop does that, so that a page that's busy
        // can be left.)
        return true;
    }

private:
    std::shared_ptr<TabStrip> s_;
    std::shared_ptr<RenderTabStrip> node_;
};

std::shared_ptr<Element> TabStripWidget::createElement() noexcept { return std::make_shared<TabStripElement>(shared_from_this(), s_); }

class WebPageElement : public Element {
public:
    WebPageElement(std::shared_ptr<Widget> widget, std::shared_ptr<RenderWebPage> node, Browser* browser) : node_(node), browser_(browser) {
        widget_ = std::move(widget);
        renderNode_ = std::move(node);
    }
    void mount(std::shared_ptr<Element> parent) noexcept override {
        parent_ = parent;
        renderNode_->setOwnerElement(shared_from_this());   // (for Tab to find it, from the Browser's bars)
        node_->onDrawn([weak = weak_from_this()] {
            if (const auto self = weak.lock()) static_cast<WebPageElement*>(self.get())->drawn();
        });
        if (browser_) browser_->on_keys_to = [weak = weak_from_this()](const std::shared_ptr<Page>& frame) {
            if (const auto self = weak.lock()) static_cast<WebPageElement*>(self.get())->keysTo(frame);
        };
        if (browser_) browser_->on_field = [weak = weak_from_this()] {
            if (const auto self = weak.lock()) static_cast<WebPageElement*>(self.get())->imeFollows();
        };
    }
    void update(std::shared_ptr<Widget> w) noexcept override { widget_ = std::move(w); }
    void unmount() noexcept override {}

    // One of the Browser's shortcuts, pressed while the page has the keyboard: the page hears of
    // it first (Ctrl+H is an editor's own Replace). True: it kept it (preventDefault), and the
    // Browser does nothing. Else it isn't told again, should the key come here after all.
    bool offerKey(const fbx::shared::InputMessage& key) {
        told_key_ = 0;
        if (!node_->page() || node_->openPopup()) return false;   // (a list that's open has the keys)
        Page* page = inputPage();
        if (!page || !page->script) return false;
        g_keys_last = true;
        const bool go_on = keyToScript(page, key);
        if (go_on) told_key_ = key.value_a_;
        return !go_on;
    }
    void keyUsed() { told_key_ = 0; }

    [[nodiscard]] bool handleEvent(const fbx::shared::InputMessage& event) noexcept override {
        using fbx::shared::InputEventType;
        if (browser_) browser_->touched();
        const auto at = node_->getAbsoluteOffset();
        const float x = (static_cast<float>(event.value_a_) - at.x_) / g_zoom;   // (in the page's pixels)
        const float y = (static_cast<float>(event.value_b_) - at.y_) / g_zoom;
        Page* page = node_->page();
        // A press anywhere on the page, whatever is there and with any button: the keyboard is the
        // page's, no longer the address field's or the find bar's.
        if (event.type_ == InputEventType::MouseButton && event.char_value_ != 0) XApplication::requestFocus(shared_from_this());
        // The wheel, and a pinch: the page's scripts first (a map zooms by them). What they
        // cancel is theirs; else it scrolls, or zooms the page.
        if (event.type_ == InputEventType::GesturePinchBegin || event.type_ == InputEventType::GesturePinchEnd) {
            pinched_ = 1;
            return false;
        }
        if (event.type_ == InputEventType::GesturePinchUpdate) {
            const float scale = static_cast<float>(event.modifiers_) / 1000.0f;
            if (scale <= 0) return false;
            return wheelToPage(-100 * std::log(scale / std::exchange(pinched_, scale)), 2);
        }
        // Ctrl+wheel: zoom, a step a notch (a touchpad's small moves added up to one).
        if (event.type_ == InputEventType::MouseWheel) {
            if (event.value_a_ != 0 && event.value_b_ == 0)          // (across, on a touchpad)
                return !(event.modifiers_ & 2) && wheelToPage(0, event.modifiers_, static_cast<float>(event.value_a_) * 100 / fbx::shared::kWheelNotch / g_zoom);
            if (wheelToPage(static_cast<float>(event.value_b_) * 100 / fbx::shared::kWheelNotch / g_zoom, event.modifiers_)) return true;
            if (!(event.modifiers_ & 2) || !browser_) return false;
            wheel_zoom_ += event.value_b_;
            while (std::abs(wheel_zoom_) >= fbx::shared::kWheelNotch) {
                const int step = wheel_zoom_ > 0 ? -1 : 1;   // (down is out)
                wheel_zoom_ += step * fbx::shared::kWheelNotch;
                browser_->zoomStep(step);
            }
            return true;
        }
        // The right button: the page's menu, on letting go (as in Windows). It isn't a click.
        constexpr uint32_t kRightButton = 273;
        if (event.type_ == InputEventType::MouseButton && (event.modifiers_ >> 16) == kRightButton) {
            // (Its scripts hear of the button too: a map turns by dragging with it.)
            const bool down = event.char_value_ != 0;
            if (page && page->script && !node_->openPopup()) {
                if (down) XApplication::capturePointerBeyond(shared_from_this());
                const PressedIn to = down ? pressedAt(x, y) : right_press_;
                right_press_ = down ? to : PressedIn{};
                if (down) keysTo(to.frame.lock());   // (the page's, or the frame's it's in)
                tellPress(to, down, x, y, 2, event.modifiers_);
            }
            if (!down) contextMenu(static_cast<float>(event.value_a_), static_cast<float>(event.value_b_), x, y);
            return true;
        }
        // A scrolling box's bar: pressed, it's dragged, and the page doesn't hear of that.
        if (bar_drag_.box) {
            if (event.type_ == InputEventType::MouseMove) node_->dragBar(bar_drag_, x, y);
            else if (event.type_ == InputEventType::MouseButton && event.char_value_ == 0) {
                node_->holdBar(bar_drag_, false);
                bar_drag_ = {};
                node_->letGoOfBar();
            }
            if (event.type_ == InputEventType::MouseMove || event.type_ == InputEventType::MouseButton) return true;
        }
        if (event.type_ == InputEventType::MouseButton && event.char_value_ != 0 && (event.modifiers_ >> 16) != 274 && page && !node_->openPopup())
            if (const auto bar = node_->barAt(x, y)) {
                bar_drag_ = *bar;
                node_->holdBar(bar_drag_, true);
                XApplication::capturePointerBeyond(shared_from_this());
                return true;
            }
        if ((event.type_ == InputEventType::MouseMove || event.type_ == InputEventType::MouseButton) && page && !node_->openPopup())
            if (handleFramePointer(event, x, y)) return true;
        if (event.type_ == InputEventType::MouseMove) {
            const web::Node* c = node_->controlAt(x, y);
            if (selecting_text_) node_->extendSelection(x, y);
            if (selecting_field_ && page && page->forms.focused == selecting_field_) {   // a drag in a field: its caret follows
                const size_t at = node_->caretAt(selecting_field_, x, y);
                if (at != page->forms.caret) {
                    page->forms.caret = at;
                    changed();
                }
            }
            node_->setCursor(shapeAt(x, y));
            if (page && !node_->openPopup()) {
                if (slide_.node) slideTo(x);
                web::Node* over = node_->nodeAt(x, y);
                auto* from = const_cast<web::Node*>(page->forms.hovered);
                if (over != from) {
                    page->forms.hovered = over;
                    node_->stateChanged();
                }
                if (page->script) {
                    page->script->setModifiers(event.modifiers_);
                    page->script->pointerMoved(over, from, x, y);
                    if (dirtied(page)) changed();
                }
            }
            return false;
        }
        if (event.type_ == InputEventType::MouseButton) {
            const bool down = event.char_value_ != 0;
            // An open list takes the click: an option picks it, anywhere else closes it.
            if (const web::Node* select = node_->openPopup(); select && page) {
                if (!down) return true;
                const int row = node_->popupRowAt(x, y);
                Page* owner = node_->popupPage();
                if (owner && row >= 0 && !web::optionsOf(select)[static_cast<size_t>(row)]->attr("disabled")) {
                    owner->forms.select(select, row);
                    if (owner->script) {
                        owner->script->input(const_cast<web::Node*>(select));
                        owner->script->change(const_cast<web::Node*>(select));
                    }
                }
                node_->closeSelect();
                press_taken_ = true;
                changed();
                return true;
            }
            if (down) press_taken_ = false;
            // While it's held the moves come here, wherever it goes: a drag doesn't end at
            // the window's edge.
            if (down && page) XApplication::capturePointerBeyond(shared_from_this());
            const int button = (event.modifiers_ >> 16) == 274 ? 1 : 0;
            if (page && page->script) page->script->setModifiers(event.modifiers_);
            const web::Node* control = page ? node_->controlAt(x, y) : nullptr;
            const web::ControlKind kind = web::controlKind(control);
            web::Node* pressed_on = page ? const_cast<web::Node*>(page->forms.pressed) : nullptr;
            if (down && !key_frame_.expired()) keysTo(nullptr);
            if (down) g_keys_last = false;
            if (down) keysFrom(page ? node_->nodeAt(x, y) : nullptr);        // (Tab goes on from there)
            if (page) {
                page->forms.pressed = down ? node_->nodeAt(x, y) : nullptr;
                if (page->forms.pressed != pressed_on) node_->stateChanged();
            }
            if (down) g_last_activation = std::chrono::steady_clock::now();   // (what lets a video play with sound)
            if (down && page) page->activated = true;
            if (down && page && page->script) {
                // A press a script cancels moves no focus.
                const bool go_on = page->script->pointerPressed(node_->nodeAt(x, y), true, x, y, button);
                if (dirtied(page)) changed();
                if (!go_on) {
                    pressed_control_ = control;
                    if (!control) return handleLinkClick(down, x, y, event.modifiers_);
                    return true;
                }
            }
            if (!down) slideEnd();                    // (its `change` before the click, as in Chromium)
            if (!down) released_ = linkHere(x, y);   // (before the scripts: one may change the link, or take it away)
            if (!down && page && page->script) {
                // Scripts hear the click first, and may cancel what it would do. It's at what
                // both the press and the letting go were on.
                web::Node* target = node_->nodeAt(x, y);
                (void)page->script->pointerPressed(target, false, x, y, button);
                while (pressed_on && target && !web::isOrHolds(target, pressed_on)) target = target->parent ? target->parent : target->shadow_host;
                if (std::exchange(press_taken_, false)) target = nullptr;   // (the press was for a list that was open over the page)
                const bool go_on = button == 1 ? page->script->auxClick(target, x, y) : page->script->click(target, x, y);
                if (dirtied(page)) changed();
                if (!go_on) {
                    pressed_control_ = nullptr;
                    pressed_ = {};
                    return true;
                }
            }
            if (down) {
                pressed_control_ = control;
                // (Any press: what's selected goes. But a button may be the page's own, for just that.)
                // An editable box: the caret goes there, and it has the keyboard. (Shift: from where it was.)
                const web::Node* host = control || !page ? nullptr : web::editingHost(node_->nodeAt(x, y));
                const bool on = host && (event.modifiers_ & 1) && page->forms.focused == host && node_->selectionHost() == host;
                if (!on && (!control || web::isTypedInto(kind))) node_->clearSelection();
                selecting_text_ = false;
                selecting_field_ = nullptr;
                // Presses counted: a double and a triple click are near each other in
                // place and time. (Not the middle button's.)
                constexpr uint32_t kMiddleButton = 274;
                const bool middle = (event.modifiers_ >> 16) == kMiddleButton;
                if (!middle) countPress(x, y);
                if (web::isTypedInto(kind)) {
                    // In a field: the caret there, and dragging selects; twice, the word;
                    // three times, all of it. (Shift: from where the caret was.)
                    const size_t at = node_->caretAt(control, x, y);
                    const bool extend = (event.modifiers_ & 1) && page && page->forms.focused == control;
                    const size_t from = extend ? page->forms.anchor : at;
                    if (!extend || page->forms.focused != control) focusField(control, at);
                    if (page && page->forms.focused == control && !middle) {
                        if (clicks_ == 2 && web::controlKind(inputPage()->forms.focused) == web::ControlKind::Password) edit([](TextEditState& e) { e.selectAll(); });
                        else if (clicks_ == 2) edit([&](TextEditState& e) { e.cursor = at; wordAt(e); });
                        else if (clicks_ == 3) edit([](TextEditState& e) { e.selectAll(); });
                        else {
                            page->forms.anchor = from;
                            page->forms.caret = at;
                            selecting_field_ = control;
                            changed();
                        }
                    }
                    return true;
                }
                if (host) {
                    pressed_ = {};   // (a link in it is text there)
                    if (!middle) {
                        if (on) node_->extendSelection(x, y);
                        else node_->beginSelection(x, y, clicks_, nullptr, host);
                        selecting_text_ = on || clicks_ == 1;
                    }
                    focusHost(host);
                    return true;
                }
                if (kind == web::ControlKind::Range && !web::isDisabled(control)) {
                    holdControl(node_->sharedPage(), control);
                    if (!middle) slideFrom(node_->sharedPage(), control, x);
                    return true;
                }
                blur();
                if (control) return true;
                // The left button on text: a selection begins (a link's text is clicked, not
                // selected); twice, the word; three times, the paragraph.
                if (!middle) {
                    bool none = node_->linkAt(x, y) != nullptr;
                    if (!none && page && page->script) {   // (a page may say no: selectstart)
                        const std::shared_ptr<Page> asked = node_->sharedPage();
                        none = !page->script->selectionStarts(node_->nodeAt(x, y));
                        if (node_->sharedPage() != asked) return true;   // (its script went somewhere else)
                        if (dirtied(page)) changed();
                    }
                    node_->beginSelection(x, y, none ? 0 : clicks_);
                    selecting_text_ = !none && clicks_ == 1;
                }
            } else if (control && control == pressed_control_) {
                pressed_control_ = nullptr;
                activate(control);
                return true;
            }
            pressed_control_ = nullptr;
            if (!down) {
                selecting_text_ = false;
                selecting_field_ = nullptr;
            }
            if (!down && browser_ && !node_->hasSelection() && browser_->toggleDetails(node_->nodeAt(x, y))) {
                changed();
                return true;
            }
            return handleLinkClick(down, x, y, event.modifiers_);
        }
        if (!page) return false;
        if (const web::Node* select = node_->openPopup()) {
            if (event.type_ != InputEventType::KeyPress || event.value_b_ == 0) return true;
            constexpr int kUp = 103, kDown = 108, kEnter = 28, kEsc = 1;
            if (event.value_a_ == kUp || event.value_a_ == kDown) node_->movePopupHighlight(event.value_a_ == kUp ? -1 : 1);
            else if (event.value_a_ == kEnter) {
                Page* owner = node_->popupPage();
                if (owner && node_->popupHighlight() >= 0) {
                    owner->forms.select(select, node_->popupHighlight());
                    if (owner->script) {
                        owner->script->input(const_cast<web::Node*>(select));
                        owner->script->change(const_cast<web::Node*>(select));
                    }
                }
                node_->closeSelect();
            } else if (event.value_a_ == kEsc) node_->closeSelect();
            changed();
            return true;
        }
        page = inputPage();
        if (event.type_ == InputEventType::KeyPress && event.value_b_ != 0) g_keys_last = true;
        const web::Node* field = page->forms.focused;
        const bool told = std::exchange(told_key_, 0) == event.value_a_ && event.type_ == InputEventType::KeyPress && event.value_b_ != 0;
        if (page->script && event.type_ == InputEventType::KeyPress && !told) {   // (told: offerKey did)
            const bool go_on = keyToScript(page, event);
            if (!go_on && (field || event.value_a_ == 15 || isScrollKey(event))) return true;   // (Tab: a page's dialog keeps it)
        }
        if (event.type_ == InputEventType::KeyPress && event.value_b_ != 0 && event.value_a_ == 15 && !(event.modifiers_ & (2u | 4u | 8u))) {
            focusNext(event.modifiers_ & 1 ? -1 : 1);   // Tab: the next thing on the page (or the one before)
            return true;
        }
        if (!field) {
            if (event.type_ == InputEventType::ImeCommit) composed_ = {};   // (its field was left: it's finished there)
            return scrollKey(nullptr, event);
        }
        if (web::controlKind(field) == web::ControlKind::None && web::editingHost(field) == field) return editorKey(page, field, event);
        if (!web::isTypedInto(web::controlKind(field))) return keyOn(page, field, event) || (inputPage() == page && scrollKey(page->forms.focused, event));
        if (event.type_ == InputEventType::ImeCommit) {
            if (!ime_text_.take(event)) return true;   // (more of it follows)
            if (compose(ime_text_.text(), true)) return true;
            // (Finished once its field was left, come back to or not: it's in there already.)
            if (const Composed was = std::exchange(composed_, {}); was.field && was.text == ime_text_.text() && !(was.field == field && composesIn(page, field))) return true;
            if (!ime_text_.text().empty())
                edit([&](TextEditState& e) {
                    e.anchor = ime_text_.replaceFrom(e.text, e.cursor);   // what it was made from
                    e.insert(ime_text_.text());
                }, ime_text_.text() == " " ? EditKind::Boundary : EditKind::Insert);
            return true;
        }
        if (event.type_ == InputEventType::ImePreedit) {
            if (ime_text_.take(event)) (void)compose(ime_text_.text(), false);
            return true;
        }
        if (event.type_ == InputEventType::ImeQuery) {
            answerIme(page, field, event.value_a_);
            return true;
        }
        if (event.type_ != InputEventType::KeyPress || event.value_b_ == 0) return event.type_ == InputEventType::KeyPress;
        const bool ctrl = event.modifiers_ & 2, shift = event.modifiers_ & 1;
        const int kc = event.value_a_;
        const bool multiline = web::controlKind(field) == web::ControlKind::TextArea;
        if (kc == 28 || kc == 96) {
            if (multiline) edit([](TextEditState& e) { e.insert('\n'); });
            else {
                // (What's been typed is told of first, whether or not there's a form.)
                if (page->script) {
                    page->script->committed(const_cast<web::Node*>(field));
                    if (dirtied(page)) changed();
                    if (inputPage() != page || page->forms.focused != field) return true;
                }
                submitFrom(field);
            }
            return true;
        }
        if (ctrl && kc == 30) { edit([](TextEditState& e) { e.selectAll(); }); return true; }
        if (ctrl && (kc == 44 || kc == 21)) { undo(kc == 44 && !shift); return true; }   // Ctrl+Z; Ctrl+Y, Ctrl+Shift+Z
        // Copy and Cut: what's selected (nothing, with nothing selected); never a password.
        if (ctrl && (kc == 46 || kc == 45)) {
            const bool hidden = web::controlKind(field) == web::ControlKind::Password;
            std::string selected;
            edit([&](TextEditState& e) { selected = e.selectedText(); });
            if (hidden || selected.empty()) return true;
            if (browser_->copyFrom(inputPage(), field, kc == 45, selected) && kc == 45) edit([](TextEditState& e) { e.deleteSelection(); }, EditKind::Boundary, "deleteByCut");
            return true;
        }
        if (ctrl && kc == 47) {
            if (auto* bus = XApplication::getBus()) {
                std::weak_ptr<Element> self = shared_from_this();
                Clipboard::getString(*bus, [this, self](const std::string& pasted) {
                    if (self.lock()) pasteInField(pasted);
                });
            }
            return true;
        }
        switch (kc) {
            case 14: case 111: case 105: case 106: {   // Backspace, Delete, Left, Right (Shift: selecting)
                const bool back = kc == 14 || kc == 105, takes = kc == 14 || kc == 111;
                if (!ctrl) {
                    edit([&](TextEditState& e) { takes ? (back ? e.backspace() : e.deleteForward()) : back ? e.moveLeft(shift) : e.moveRight(shift); },
                         takes ? EditKind::Delete : EditKind::Boundary);
                    return true;
                }
                const bool hidden = web::controlKind(field) == web::ControlKind::Password;   // (where its words are isn't told)
                edit([&](TextEditState& e) {           // with Ctrl: a word
                    const size_t to = hidden ? (back ? 0 : e.text.size()) : back ? e.wordBefore(e.cursor) : e.wordAfter(e.cursor);
                    if (!takes) return e.setCursor(to, shift);
                    if (!e.hasSelection()) e.anchor = to;
                    e.deleteSelection();
                });
                return true;
            }
            case 104: case 109: return scrollKey(field, event);   // Page Up and Down
            case 103:                                                        // Up and Down, in a text area
            case 108: {
                if (!multiline) return true;
                float x = page->forms.caret == line_caret_ ? line_x_ : -1;   // (past a short line, back out as far as it was)
                edit([&](TextEditState& e) {
                    e.cursor = node_->caretByLine(page, field, e.text, e.cursor, kc == 103 ? -1 : 1, x);
                    if (!shift) e.anchor = e.cursor;
                });
                line_caret_ = page->forms.caret;
                line_x_ = x;
                return true;
            }
            case 102:                                                        // (its line's, in a text area; with Ctrl, all of it's)
            case 107:
                edit([&](TextEditState& e) {
                    if (!multiline || ctrl) return kc == 102 ? e.moveHome(shift) : e.moveEnd(shift);
                    const size_t before = e.cursor ? e.text.rfind('\n', e.cursor - 1) : std::string::npos;
                    const size_t end = e.text.find('\n', e.cursor);
                    e.cursor = kc == 102 ? (before == std::string::npos ? 0 : before + 1) : std::min(end, e.text.size());
                    if (!shift) e.anchor = e.cursor;
                });
                return true;
            case 1: blur(); return true;   // Esc
            default: break;
        }
        if (event.char_value_ != 0 && !ctrl) {
            const uint32_t cp = static_cast<uint32_t>(event.char_value_);
            std::string utf8;
            if (cp < 0x80) utf8 += static_cast<char>(cp);
            else if (cp < 0x800) { utf8 += static_cast<char>(0xC0 | (cp >> 6)); utf8 += static_cast<char>(0x80 | (cp & 0x3F)); }
            else if (cp < 0x10000) { utf8 += static_cast<char>(0xE0 | (cp >> 12)); utf8 += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); utf8 += static_cast<char>(0x80 | (cp & 0x3F)); }
            else { utf8 += static_cast<char>(0xF0 | (cp >> 18)); utf8 += static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); utf8 += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); utf8 += static_cast<char>(0x80 | (cp & 0x3F)); }
            (void)shift;
            edit([&](TextEditState& e) { e.insert(utf8); }, utf8 == " " ? EditKind::Boundary : EditKind::Insert);
            return true;
        }
        return true;   // a field being typed into keeps its keys
    }

    // Tab goes through the page (its scripts hear of it first), and past its last on to the bars.
    [[nodiscard]] bool wantsTabKey() const noexcept override { return node_->holdsStops(); }
    [[nodiscard]] bool wantsShiftTab() const noexcept override { return node_->holdsStops(); }
    [[nodiscard]] bool tabInto(bool forward, bool pressed) noexcept override {
        if (!pressed) {
            keysTo(nullptr);
            blur();
            keysFrom(nullptr);
        }
        if (!goToStop(forward)) return false;
        XApplication::requestFocus(shared_from_this());
        return true;
    }

private:
    // Where the pointer was pressed: in a frame, or (with none) in the page itself.
    struct PressedIn {
        std::weak_ptr<Page> frame;
        const web::Node* iframe = nullptr;
    };
    PressedIn right_press_;
    float pinched_ = 1;   // how far apart a pinch's fingers are, of where they began

    // The pointer's shape there: what the page's style says, else what it's on.
    [[nodiscard]] CursorShape shapeAt(float x, float y) const {
        const CursorShape plain = node_->onText(x, y) ? CursorShape::Text : CursorShape::Default;
        if (const auto hit = node_->page() && !node_->openPopup() ? frameUnder(x, y) : std::nullopt) {
            if (const uint8_t shape = node_->frameCursorOf(hit->page.get(), hit->node)) return static_cast<CursorShape>(shape);
            return hit->link.empty() ? plain : CursorShape::Pointer;
        }
        const web::Node* n = node_->nodeAt(x, y);
        if (const uint8_t shape = node_->cursorOf(n)) return static_cast<CursorShape>(shape);
        const web::Node* c = node_->controlAt(x, y);
        if (web::isTypedInto(web::controlKind(c)) || (!c && web::editingHost(n))) return CursorShape::Text;
        return c || node_->linkAt(x, y) ? CursorShape::Pointer : plain;
    }
    // The page was drawn: what's under a pointer that's still may be another thing now (it
    // scrolled, a banner slid in). The shape's kept right; its scripts hear of no move.
    void drawn() {
        float x = 0, y = 0;
        XApplication::cursorPosition(x, y);
        const auto at = node_->getAbsoluteOffset();
        x = (x - at.x_) / g_zoom, y = (y - at.y_) / g_zoom;
        if (x >= 0 && y >= 0 && x < node_->pageWidth() && y < node_->pageHeight()) node_->setCursor(shapeAt(x, y));
    }

    // The innermost frame there, if it's on one.
    [[nodiscard]] std::optional<RenderWebPage::FrameHit> frameUnder(float x, float y) const {
        const web::Node* over = node_->nodeAt(x, y);
        std::optional<RenderWebPage::FrameHit> hit;
        if (over && over->isHtml("iframe")) hit = node_->frameAt(over, x, y);
        for (int depth = 0; hit && hit->node && hit->node->isHtml("iframe") && depth < 3; ++depth) {
            std::optional<RenderWebPage::FrameHit> deeper = node_->frameAt(hit->node, x, y);
            if (!deeper) break;
            hit = std::move(deeper);
        }
        return hit;
    }
    [[nodiscard]] PressedIn pressedAt(float x, float y) const {
        const auto hit = frameUnder(x, y);
        return hit ? PressedIn{hit->page, hit->iframe} : PressedIn{};
    }
    // A button pressed or let go, told to the scripts of where it was pressed.
    void tellPress(const PressedIn& in, bool down, float x, float y, int button, uint32_t modifiers) {
        if (!in.iframe) {
            Page* page = node_->page();
            if (!page || !page->script) return;
            page->script->setModifiers(modifiers);
            (void)page->script->pointerPressed(node_->nodeAt(x, y), down, x, y, button);
            if (dirtied(page)) changed();
        } else if (const auto child = in.frame.lock(); child && child->script) {
            const auto hit = node_->frameAt(in.iframe, x, y);
            const auto at = node_->inFrame(in.iframe, x, y).value_or(std::pair{0.0f, 0.0f});
            child->script->setModifiers(modifiers);
            (void)child->script->pointerPressed(hit && hit->page == child ? hit->node : nullptr, down, at.first, at.second, button);
            if (dirtied(child)) node_->frameChanged();
        }
    }
public:
    // In a breath (XApplication::breathe: a script is running): whether a turn of it is for
    // after, as a listener of what it's over may use it, or as it zooms. Run there, in the
    // middle of another script, a map's would find its page half changed.
    bool wheelWaits(uint32_t modifiers) {
        Page* page = node_->page();
        if (!page || (modifiers & 2)) return true;
        float cx = 0, cy = 0;
        XApplication::cursorPosition(cx, cy);
        const Offset at = node_->getAbsoluteOffset();
        const float x = (cx - at.x_) / g_zoom, y = (cy - at.y_) / g_zoom;
        const auto hit = frameUnder(x, y);
        const web::PageScript* script = hit && hit->page ? hit->page->script.get() : page->script.get();
        return script && script->wheelHeard(hit && hit->page ? hit->node : node_->nodeAt(x, y)) == web::PageScript::WheelHeard::MayKeep;
    }

private:
    // One that scrolled at once, told to those that only hear of it.
    void tellWheel(float x, float y, float dx, float dy, uint32_t modifiers) {
        Page* page = node_->page();
        if (!page) return;
        const auto hit = frameUnder(x, y);
        Page* const in = hit && hit->page ? hit->page.get() : page;
        if (!in->script) return;
        in->script->setModifiers(modifiers);
        (void)(hit && hit->page ? in->script->wheel(hit->node, hit->x, hit->y, dx, dy) : in->script->wheel(const_cast<web::Node*>(node_->nodeAt(x, y)), x, y, dx, dy));
        if (!dirtied(in)) return;
        if (in == page) changed();
        else node_->frameChanged();
    }
    // The wheel turned `dy` pixels' worth (down: more than 0) where the pointer is. True:
    // the page's scripts, or its frame's, used it.
    bool wheelToPage(float dy, uint32_t modifiers, float dx = 0) {
        Page* page = node_->page();
        if (!page || node_->openPopup()) return false;
        float cx = 0, cy = 0;
        XApplication::cursorPosition(cx, cy);
        for (auto p = node_->parent(); p; p = p->parent()) {   // (not what's scrolled under the bars)
            const Offset at = p->getAbsoluteOffset();
            const Size size = p->getSize();
            if (cx < at.x_ || cy < at.y_ || cx >= at.x_ + size.width_ || cy >= at.y_ + size.height_) return false;
        }
        const Offset at = node_->getAbsoluteOffset();
        const float x = (cx - at.x_) / g_zoom, y = (cy - at.y_) / g_zoom;
        const auto turn = [&](const web::Node* over) {
            // A box that scrolls by itself, under the pointer. (Ctrl: the page's zoom; Shift: across.)
            if (modifiers & 2) return false;
            return modifiers & 1 ? node_->wheelBoxes(over, dx + dy, 0) : node_->wheelBoxes(over, dx, dy);
        };
        if (XApplication::breathing()) {   // (see wheelWaits: nobody may keep this one)
            XApplication::post([this, self = std::weak_ptr(shared_from_this()), was = std::weak_ptr(node_->sharedPage()), x, y, dx, dy, modifiers] {
                const auto there = self.lock();
                if (const auto shown = was.lock(); there && shown && shown == node_->sharedPage()) tellWheel(x, y, dx, dy, modifiers);
            });
            return turn(node_->deepestAt(x, y));
        }
        if (const auto hit = frameUnder(x, y); hit && hit->page) {
            if (hit->page->script) {
                hit->page->script->setModifiers(modifiers);
                const bool go_on = hit->page->script->wheel(hit->node, hit->x, hit->y, dx, dy);
                if (dirtied(hit->page)) node_->frameChanged();
                if (!go_on) return true;
            }
            return turn(node_->deepestAt(x, y));
        }
        const web::Node* over = node_->nodeAt(x, y);
        if (page->script) {
            page->script->setModifiers(modifiers);
            const bool go_on = page->script->wheel(const_cast<web::Node*>(over), x, y, dx, dy);
            if (dirtied(page)) changed();
            if (!go_on) return true;
            over = node_->nodeAt(x, y);   // (what was there may be gone)
        }
        return turn(over);
    }

    // Presses counted: a double and a triple click are near each other in place and time.
    void countPress(float x, float y) {
        const auto now = std::chrono::steady_clock::now();
        const bool again = now - last_press_ < std::chrono::milliseconds(500) && std::abs(x - last_press_x_) < 4 && std::abs(y - last_press_y_) < 4;
        clicks_ = again ? clicks_ % 3 + 1 : 1;
        last_press_ = now;
        last_press_x_ = x;
        last_press_y_ = y;
    }

    // The pointer over a frame, or pressed in one: the frame's script hears it, at where it
    // is in the frame; a click on a link there follows it. False: not a frame's.
    bool handleFramePointer(const fbx::shared::InputMessage& event, float x, float y) {
        using fbx::shared::InputEventType;
        Page* page = node_->page();
        web::Node* over = node_->nodeAt(x, y);
        // (Pressed in a frame: its letting go is the frame's too, wherever it is.)
        std::optional<RenderWebPage::FrameHit> hit = frameUnder(x, y);
        const int button = (event.modifiers_ >> 16) == 274 ? 1 : 0;
        if (slide_.node && event.type_ == InputEventType::MouseMove) slideTo(x);
        // Text being selected, in a frame or the page: wherever the pointer goes.
        if (event.type_ == InputEventType::MouseMove && selecting_text_) node_->extendSelection(x, y);
        // A drag begun in a frame, now out of it: it's still the frame's.
        const auto dragged = frame_press_.page.lock() ? PressedIn{frame_press_.page, frame_press_.iframe} : right_press_;
        if (const auto child = dragged.frame.lock(); child && event.type_ == InputEventType::MouseMove && (!hit || hit->page != child)) {
            if (const auto place = node_->inFrame(dragged.iframe, x, y); place && child->script) {
                child->script->setModifiers(event.modifiers_);
                child->script->pointerMoved(nullptr, frame_over_.lock() == child ? frame_over_node_ : nullptr, place->first, place->second);
                if (dirtied(child)) node_->frameChanged();
            }
            return true;
        }
        const bool up = event.type_ == InputEventType::MouseButton && event.char_value_ == 0;
        if (up) selecting_text_ = false;
        // And one begun in the page is the page's, over a frame too.
        if (!frame_press_.page.lock() && !right_press_.iframe && page && page->script && page->script->pointerHeld()) return false;
        if (up && !frame_press_.page.lock()) return false;
        if (up && frame_press_.page.lock()) {
            std::shared_ptr<Page> child = frame_press_.page.lock();
            const FramePress press = std::move(frame_press_);
            frame_press_ = {};
            slideEnd();
            if (!hit || hit->page != child) hit = node_->frameAt(press.iframe, x, y);
            web::Node* target = hit && hit->page == child ? hit->node : nullptr;
            bool go_on = true;
            if (child->script) {
                const auto place = node_->inFrame(press.iframe, x, y).value_or(std::pair{0.0f, 0.0f});
                child->script->setModifiers(event.modifiers_);
                (void)child->script->pointerPressed(target, false, place.first, place.second, button);
                if (target) go_on = button == 1 ? child->script->auxClick(target, hit->x, hit->y) : child->script->click(target, hit->x, hit->y);
                if (dirtied(child)) node_->frameChanged();
            }
            if (go_on && press.control && target && web::isOrHolds(press.control, target) && !web::isTypedInto(web::controlKind(press.control)) &&
                !web::isDisabled(press.control) && inputPage() == child.get()) {
                activate(press.control);
                return true;
            }
            if (go_on && hit && !hit->link.empty() && hit->link == press.link) {
                // (To where it says now, as in the page: a script may have changed it.)
                std::string href = hit->link;
                if (target && child->doc && isOn(child->doc->documentElement(), target))
                    for (const web::Node* a = target; a; a = a->parent ? a->parent : a->shadow_host)
                        if (const std::string* h = a->isHtml("a") ? a->attr("href") : nullptr) {
                            href = web::resolveUrl(child->base, *h);
                            break;
                        }
                followInFrame(press.iframe, target, href);
            }
            return true;
        }
        if (!hit) {
            if (frame_over_.lock() && event.type_ == InputEventType::MouseMove) {
                // Gone out of the frame: what it was over hears it's left.
                if (std::shared_ptr<Page> was = frame_over_.lock(); was && was->script) {
                    was->script->pointerMoved(nullptr, frame_over_node_, 0, 0);
                    if (dirtied(was)) node_->frameChanged();
                }
                frame_over_.reset();
                frame_over_node_ = nullptr;
            }
            return false;
        }
        if (page && page->forms.hovered != over) {
            page->forms.hovered = over;
            node_->stateChanged();
        }
        Page& child = *hit->page;
        if (event.type_ == InputEventType::MouseMove) {
            node_->setCursor(shapeAt(x, y));
            web::Node* from = frame_over_.lock() == hit->page ? frame_over_node_ : nullptr;
            if (child.script) {
                child.script->setModifiers(event.modifiers_);
                child.script->pointerMoved(hit->node, from, hit->x, hit->y);
                if (dirtied(&child)) node_->frameChanged();
            }
            frame_over_ = hit->page;
            frame_over_node_ = hit->node;
            return true;
        }
        // Pressed.
        g_last_activation = std::chrono::steady_clock::now();
        hit->page->activated = true;
        frame_press_ = {hit->page, hit->iframe, hit->link};
        XApplication::capturePointerBeyond(shared_from_this());   // (as in the page: a drag goes on outside)
        bool go_on = true;
        if (child.script) {
            child.script->setModifiers(event.modifiers_);
            go_on = child.script->pointerPressed(hit->node, true, hit->x, hit->y, button);
            if (dirtied(&child)) node_->frameChanged();
        }
        keysTo(hit->page);
        keysFrom(hit->node ? hit->node : child.doc ? child.doc->documentElement() : nullptr);
        selecting_text_ = false;
        if (go_on) {
            const web::Node* control = nullptr;
            for (const web::Node* n = hit->node; n && !control; n = n->parent)
                if (web::controlKind(n) != web::ControlKind::None) control = n;
            const web::Node* host = control ? nullptr : web::editingHost(hit->node);
            const bool on = host && (event.modifiers_ & 1) && child.forms.focused == host && node_->selectionHost() == host;
            if (control && web::isTypedInto(web::controlKind(control)) && !web::isDisabled(control)) focusField(control, child.forms.value(control).size());
            else if (control && web::controlKind(control) == web::ControlKind::Range && !web::isDisabled(control)) {
                holdControl(hit->page, control);
                if (button == 0) slideFrom(hit->page, control, x);
            } else if (!host) blur();
            frame_press_.control = control;
            // Its text, as the page's: a drag selects, two presses a word, three the paragraph.
            selecting_field_ = nullptr;
            if (button == 0) countPress(x, y);
            bool refused = false;   // (by the page: selectstart)
            if (host) {
                frame_press_.link.clear();
                if (button == 0 && on) node_->extendSelection(x, y);
                else if (button == 0) node_->beginSelection(x, y, clicks_, hit->iframe, host);
                focusHost(host);
            } else if (!control) {
                if (button == 0 && hit->link.empty() && child.script) {
                    refused = !child.script->selectionStarts(hit->node);
                    if (dirtied(&child)) node_->frameChanged();
                    // (Its script may have put another page in the frame, or taken the frame away.)
                    if (const auto now = node_->frameAt(hit->iframe, x, y); !now || now->page != hit->page) return true;
                }
                node_->beginSelection(x, y, button != 0 || !hit->link.empty() || refused ? 0 : clicks_, hit->iframe);
            }
            else if (web::isTypedInto(web::controlKind(control))) node_->clearSelection();
            selecting_text_ = !control && !refused && button == 0 && (host || hit->link.empty()) && (on || clicks_ == 1);
        }
        return true;
    }
    struct FramePress {
        std::weak_ptr<Page> page;
        const web::Node* iframe = nullptr;
        std::string link;
        const web::Node* control = nullptr;   // the form control pressed on
    };
    std::weak_ptr<Page> key_frame_;   // the frame typed into (none: the page)
    int wheel_zoom_ = 0;   // Ctrl+wheel turned, not yet a step of zoom
    FramePress frame_press_;
    std::weak_ptr<Page> frame_over_;
    web::Node* frame_over_node_ = nullptr;

    // The right-click menu at (wx, wy) in the window, for what's at (x, y) on the page: a
    // field's editing, a link's or an image's, or the page's. The page's scripts hear
    // contextmenu first, and one that cancels it shows its own.
    void contextMenu(float wx, float wy, float x, float y) {
        Page* page = node_->page();
        if (!page || !browser_) return;
        if (node_->openPopup()) {
            node_->closeSelect();
            changed();
        }
        web::Node* target = node_->nodeAt(x, y);
        if (page->script && target) {
            const bool go_on = page->script->contextMenu(target, x, y);
            if (dirtied(page)) changed();
            if (!go_on) return;
        }
        Browser* browser = browser_;
        const std::weak_ptr<Element> self = shared_from_this();
        const auto copy = [](const std::string& text) {
            if (auto* bus = XApplication::getBus()) toClipboard(*bus, text);
        };
        std::vector<MenuItem> items;
        const web::Node* control = node_->controlAt(x, y);
        const web::ControlKind kind = web::controlKind(control);
        if (control && web::isTypedInto(kind) && !web::isDisabled(control)) {
            // A field: as its keys do, on what's selected in it (a right-click in the
            // selection keeps it; elsewhere the caret goes there, as in Edge).
            const bool hidden = kind == web::ControlKind::Password;
            const size_t at = node_->caretAt(control, x, y);
            if (page->forms.focused != control) focusField(control, at);
            else if (at < std::min(page->forms.anchor, page->forms.caret) || at > std::max(page->forms.anchor, page->forms.caret)) {
                page->forms.anchor = page->forms.caret = at;
                changed();
            }
            std::string selected;
            edit([&](TextEditState& e) { selected = e.selectedText(); });
            MenuItem cut{"Cut", [this, self, copy, selected] {
                if (!self.lock()) return;
                Page* in = inputPage();
                if (in && browser_->copyFrom(in, in->forms.focused, true, selected)) edit([](TextEditState& e) { e.deleteSelection(); }, EditKind::Boundary, "deleteByCut");
            }};
            cut.disabled = hidden || selected.empty();
            MenuItem copy_item{"Copy", [this, self, selected] {
                if (Page* in = self.lock() ? inputPage() : nullptr) (void)browser_->copyFrom(in, in->forms.focused, false, selected);
            }};
            copy_item.disabled = hidden || selected.empty();
            items.push_back(std::move(cut));
            items.push_back(std::move(copy_item));
            items.push_back({"Paste", [this, self] {
                auto* bus = XApplication::getBus();
                if (!bus || !self.lock()) return;
                Clipboard::getString(*bus, [this, self](const std::string& pasted) {
                    if (self.lock()) pasteInField(pasted);
                });
            }});
            items.push_back(MenuItem::sep());
            items.push_back({"Select all", [this, self] {
                if (self.lock()) edit([](TextEditState& e) { e.selectAll(); });
            }});
            Menu::showAt(wx, wy, std::move(items));
            return;
        }
        // Text selected: copied from here (wherever it's right-clicked, as in Edge).
        if (node_->hasSelection()) {
            items.push_back({"Copy", [this, self, text = node_->selectedText(), html = node_->selectedHtml()] {
                if (self.lock()) (void)browser_->copyFrom(node_->keysPage(), node_->selectedIn(), false, text, html);
            }});
            items.push_back(MenuItem::sep());
        }
        if (const std::string* href = node_->linkAt(x, y)) {
            const std::string url = web::resolveUrl(page->base, *href);
            items.push_back({"Open link in new tab", [browser, url] { XApplication::post([browser, url] { browser->openInTab(url, true); }); }});
            items.push_back({"Copy link address", [copy, url] { copy(url); }});
            items.push_back({"Download link", [browser, url] { XApplication::post([browser, url] { browser->download(url, ""); }); }});
            items.push_back(MenuItem::sep());
        }
        for (const web::Node* n = target; n; n = n->parent)
            if (n->isHtml("img")) {
                if (const std::string* src = n->attr("src"); src && !src->empty()) {
                    const std::string url = web::resolveUrl(page->base, *src);
                    items.push_back({"Open image in new tab", [browser, url] { XApplication::post([browser, url] { browser->openInTab(url, true); }); }});
                    items.push_back({"Copy image address", [copy, url] { copy(url); }});
                    items.push_back({"Download image", [browser, url] { XApplication::post([browser, url] { browser->download(url, ""); }); }});
                    items.push_back(MenuItem::sep());
                }
                break;
            }
        MenuItem back{"Back", [browser] { XApplication::post([browser] { browser->back(); }); }};
        back.disabled = !browser->canGoBack();
        MenuItem forward{"Forward", [browser] { XApplication::post([browser] { browser->forward(); }); }};
        forward.disabled = !browser->canGoForward();
        items.push_back(std::move(back));
        items.push_back(std::move(forward));
        items.push_back({"Reload", [browser] { XApplication::post([browser] { browser->reload(); }); }});
        items.push_back(MenuItem::sep());
        items.push_back({"Find on page", [browser] { if (browser->on_find) browser->on_find(); }});
        items.push_back({"Print…", [browser] { XApplication::post([browser] { browser->print(); }); }});
        MenuItem source{"View page source", [browser] { XApplication::post([browser] { browser->viewSource(); }); }};
        source.disabled = !Browser::keepable(browser->currentUrl());
        items.push_back(std::move(source));
        items.push_back({"Open in Chromium", [browser] { openInChromium(browser->currentUrl()); }});
        Menu::showAt(wx, wy, std::move(items));
    }

    // A link under the pointer: the <a>, and what it says.
    struct LinkOn {
        const web::Node* node = nullptr;   // (compared, and read only once it's known to be on the page still)
        std::string href, target;
        std::optional<std::string> download;   // <a download>: kept, not gone to
    };
    static void readLink(const web::Node* a, LinkOn& link) {
        link.node = a;
        const std::string *h = a->attr("href"), *t = a->attr("target"), *d = a->attr("download");
        link.href = h ? *h : std::string{};
        link.target = t ? *t : std::string{};
        link.download = d ? std::optional(*d) : std::nullopt;
    }
    [[nodiscard]] LinkOn linkHere(float x, float y) const {
        LinkOn link;
        const std::string* href = node_->linkAt(x, y);
        if (!href) return link;
        for (const web::Node* a = node_->nodeAt(x, y); a; a = a->parent ? a->parent : a->shadow_host)
            if ((a->isHtml("a") || a->isHtml("area")) && a->attr("href")) {
                readLink(a, link);
                return link;
            }
        link.href = *href;
        return link;
    }
    // Whether `n` is on the page still: looked for, as one that isn't may be gone altogether.
    [[nodiscard]] static bool isOn(const web::Node* top, const web::Node* n) {
        std::vector<const web::Node*> todo{top};
        while (!todo.empty()) {
            const web::Node* at = todo.back();
            todo.pop_back();
            if (!at) continue;
            if (at == n) return true;
            for (const auto& c : at->children) todo.push_back(&*c);
            if (at->shadow_root) todo.push_back(&*at->shadow_root);
        }
        return false;
    }

    bool handleLinkClick(bool down, float x, float y, uint32_t modifiers) {
        // A click: pressed and let go on the same link. It's the link that's the same, not
        // where it goes: a page may change that as it's clicked (Naver's search results, each
        // to its counter first), and it's gone to where it says then, as in Chrome.
        if (down) {
            pressed_ = linkHere(x, y);
            return !pressed_.href.empty();
        }
        LinkOn link = std::exchange(released_, {});
        const LinkOn from = std::exchange(pressed_, {});
        if (link.href.empty() || from.href.empty()) return false;
        // (Or another to the same place: the page made its links anew in between.)
        if (!(link.node && link.node == from.node) && link.href != from.href) return false;
        // Taken off the page meanwhile (a menu that closes): to where it said.
        const Page* page = node_->page();
        if (link.node && page && page->doc && isOn(page->doc->documentElement(), link.node)) readLink(link.node, link);
        if (link.href.empty()) return false;
        followLink(link, modifiers);
        return true;
    }

    // And one in a frame's page.
    void followInFrame(const web::Node* iframe, const web::Node* on, const std::string& href) {
        // Where it says: the frame, or the window (_top, _parent, _blank: no tabs here).
        std::string where;
        for (const web::Node* a = on; a; a = a->parent)
            if (a->isHtml("a") && a->attr("href")) {
                if (const std::string* t = a->attr("target")) where = *t;
                break;
            }
        if (where == "_blank") {
            Browser* browser = browser_;
            XApplication::post([browser, href] { browser->openInTab(href); });
        } else if (where == "_top" || where == "_parent") {
            Browser* browser = browser_;
            XApplication::post([browser, href] { browser->follow(href); });
        } else {
            XApplication::post([this, iframe, href] { node_->navigateFrame(iframe, href); });
        }
    }
    // A link of the page's followed.
    void followLink(const LinkOn& link, uint32_t modifiers) {
        // A new tab: the link's target says so (_blank, or a window by a name), or Ctrl
        // or the middle button. Not from inside the event: following it replaces what's
        // being clicked on.
        const std::string& href = link.href;
        std::string where = link.target;
        if (Page* page = node_->page(); link.download && page && browser_) {
            // (Only for its own site's files, as browsers have it; another's is gone to,
            // and downloaded then if it's a file.)
            const std::string url = web::resolveUrl(page->base, href);
            if (web::sameSite(page->url, url)) {
                Browser* browser = browser_;
                XApplication::post([browser, url, name = *link.download] { browser->download(url, name); });
                return;
            }
        }
        for (char& ch : where) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        constexpr uint32_t kCtrl = 2, kMiddleButton = 274;
        const bool behind = (modifiers & kCtrl) || (modifiers >> 16) == kMiddleButton;
        const bool tab = behind || (!where.empty() && where != "_self" && where != "_top" && where != "_parent");
        Browser* browser = browser_;
        if (tab) XApplication::post([browser, href, behind] { browser->openInTab(href, behind); });
        else XApplication::post([browser, href] { browser->follow(href); });
    }

    void changed() {
        if (Page* p = inputPage()) {
            ++p->changes;
            if (p->script) p->script->selectionMoved();
        }
        // (What blank frames' controls hold is their page's: typed there, or set here.)
        for (const auto& [iframe, child] : node_->framePages())
            if (child->live_in) ++child->changes;
        node_->invalidate();
    }

    // keydown and keyup, to the field being typed into or the page. False: a script kept it.
    bool keyToScript(Page* page, const fbx::shared::InputMessage& event) {
        const std::shared_ptr<Page> kept = key_frame_.lock();   // (a frame whose script takes it out of the page)
        const bool down = event.value_b_ != 0;
        std::string key;
        switch (event.value_a_) {
            case 28: case 96: key = "Enter"; break;
            case 14: key = "Backspace"; break;
            case 15: key = "Tab"; break;
            case 1: key = "Escape"; break;
            case 111: key = "Delete"; break;
            case 103: key = "ArrowUp"; break;
            case 108: key = "ArrowDown"; break;
            case 105: key = "ArrowLeft"; break;
            case 106: key = "ArrowRight"; break;
            case 102: key = "Home"; break;
            case 107: key = "End"; break;
            case 104: key = "PageUp"; break;
            case 109: key = "PageDown"; break;
            case 57: key = " "; break;
            default:
                if (event.char_value_ > 0 && event.char_value_ < 0x80) key = std::string(1, static_cast<char>(event.char_value_));
                else if (event.char_value_ >= 0x80) key = utf8Of(static_cast<char32_t>(event.char_value_));
                else key = "Unidentified";
        }
        int code = event.char_value_ >= 'a' && event.char_value_ <= 'z' ? event.char_value_ - 32 : event.char_value_;
        if (key == "Enter") code = 13;
        else if (key == "Escape") code = 27;
        else if (key == "Backspace") code = 8;
        else if (key == "Tab") code = 9;
        else if (key.starts_with("Arrow")) code = key == "ArrowLeft" ? 37 : key == "ArrowUp" ? 38 : key == "ArrowRight" ? 39 : 40;
        if (down) g_last_activation = std::chrono::steady_clock::now();
        if (down) page->activated = true;
        const web::Node* field = page->forms.focused;
        const bool go_on = page->script->key(field ? const_cast<web::Node*>(field) : page->live_in ? page->doc->body() : nullptr, down, key, code, event.modifiers_, event.value_a_);
        if (dirtied(page)) changed();
        return go_on;
    }

    // The input method to the field the keyboard is in, or off: where a script has put it.
    // (Not while the address or another of the window's own has the keyboard, nor for a password.)
    void imeFollows() {
        const auto focused = XApplication::getFocusedElement();
        auto* bus = XApplication::getBus();
        const Page* page = inputPage();
        if (!bus || !page || (focused && focused != shared_from_this()) || (browser_ && browser_->behind())) return;
        const web::Node* n = page->forms.focused;
        const web::ControlKind kind = web::controlKind(n);
        const bool on = n && (kind == web::ControlKind::None ? web::editingHost(n) == n : web::isTypedInto(kind) && kind != web::ControlKind::Password);
        // (With nothing of the window's holding the keyboard, what's composed would go nowhere: the page takes it.)
        if (on && !focused) return XApplication::requestFocus(shared_from_this());   // (and comes back here)
        const fbx::shared::IMEActivateRequest req{};
        if (on) bus->Call("com.freebsdx.IME", static_cast<uint32_t>(fbx::shared::IMEOpcode::Activate), {reinterpret_cast<const uint8_t*>(&req), sizeof(req)}, [](const fbx::shared::XBusMessage&) {});
        else bus->Call("com.freebsdx.IME", static_cast<uint32_t>(fbx::shared::IMEOpcode::Deactivate), {}, [](const fbx::shared::XBusMessage&) {});
    }
    void onFocused() noexcept override { imeFollows(); }

    // Keyboard focus to a field, and the input method with it (but not for a password).
    // The page typed into: the frame last pressed in (while it's still shown), or the page.
    Page* inputPage() {
        if (std::shared_ptr<Page> f = key_frame_.lock())
            for (const auto& [iframe, child] : node_->framePages())
                if (child == f) return f.get();
        key_frame_.reset();
        return node_->page();
    }
    // The input page's focus moved to a frame's page (nullptr: the page's own).
    void keysTo(const std::shared_ptr<Page>& frame) {
        if (frame == key_frame_.lock()) return;
        blur();   // (what had the focus loses it)
        key_frame_ = frame;
        node_->keysIn(frame);
    }

    // The input method asks what's before the caret, and where the caret is.
    void answerIme(Page* page, const web::Node* field, int32_t query) {
        auto* bus = XApplication::getBus();
        if (!bus || web::controlKind(field) == web::ControlKind::Password) return;
        const std::string value = page->forms.value(field);
        // (What it's putting together itself it knows.)
        const size_t to = std::min(composingIn(page, field) ? composed_.at : page->forms.caret, value.size());
        const auto [x, y, h] = node_->caretBox(field, value, to);
        sayToIme(*bus, std::string_view(value).substr(0, to), query, x, y, h);
    }
    static void sayToIme(XBusClient& bus, std::string_view value, int32_t query, float x, float y, float h) {
        const size_t to = value.size();
        fbx::shared::IMEContext c{};
        size_t from = to - std::min(to, sizeof(c.text_));
        while (from < to && (static_cast<unsigned char>(value[from]) & 0xC0) == 0x80) ++from;
        c.query_ = static_cast<uint32_t>(query);
        c.bytes_ = static_cast<uint32_t>(to - from);
        std::memcpy(c.text_, value.data() + from, to - from);
        c.x_ = x;
        c.y_ = y;
        c.height_ = h;
        bus.Call("com.freebsdx.IME", static_cast<uint32_t>(fbx::shared::IMEOpcode::Context),
                  {reinterpret_cast<const uint8_t*>(&c), sizeof(c)}, [](const fbx::shared::XBusMessage&) {});
    }
    fbx::shared::ImeText ime_text_;
    // What an input method is putting together in a field: in its value from the first letter, as in
    // other browsers, changed there with each and left there when it's finished.
    struct Composed {
        std::weak_ptr<Page> page;
        const web::Node* field = nullptr;
        size_t at = 0;                                       // where it begins in the value
        std::string text;
    };
    Composed composed_;
    // Begun in that field, which has had the keyboard since.
    [[nodiscard]] bool composesIn(Page* page, const web::Node* field) const {
        return field && composed_.field == field && composed_.page.lock().get() == page && page->forms.focused == field &&
               (!page->script || page->script->composes(field));
    }
    // And still where it was put.
    [[nodiscard]] bool composingIn(Page* page, const web::Node* field) const {
        if (!composesIn(page, field)) return false;
        const std::string value = page->forms.value(field);
        return composed_.at <= value.size() && value.compare(composed_.at, composed_.text.size(), composed_.text) == 0;
    }
    // At the end of a value that has only the first of it.
    [[nodiscard]] bool cutShort(Page* page, const web::Node* field) const {
        if (composed_.text.empty() || !composesIn(page, field) || composingIn(page, field)) return false;
        const std::string value = page->forms.value(field);
        return value.size() >= composed_.at && composed_.text.starts_with(std::string_view(value).substr(composed_.at));
    }
    // It's `text` now (`done`: and that's final; none: nothing after all). False: nothing was being
    // put together, and nothing is now.
    bool compose(const std::string& text, bool done) {
        const std::shared_ptr<Page> page = inputShared();
        const web::Node* field = page ? page->forms.focused : nullptr;
        if (!field) return false;
        // (Its scripts may go elsewhere, or put something else in it.)
        const auto tell = [&](const char* type, const std::string& data) {
            if (!page->script) return true;
            page->script->composition(const_cast<web::Node*>(field), type, data);
            if (dirtied(page)) changed();
            return inputPage() == page.get() && page->forms.focused == field;
        };
        if (composesIn(page.get(), field) && !composingIn(page.get(), field)) {
            // Its page has written the value anew: it's before the caret there, or no more.
            const std::string value = page->forms.value(field);
            const size_t caret = std::min(page->forms.caret, value.size()), n = composed_.text.size();
            if (caret >= n && value.compare(caret - n, n, composed_.text) == 0) composed_.at = caret - n;
            else {
                const std::string was = std::exchange(composed_, {}).text;
                if (!tell("compositionend", was)) return true;
            }
        }
        if (!composingIn(page.get(), field)) {
            if (done || text.empty()) return false;
            composed_ = {};
            if (!tell("compositionstart", {})) return true;
            composed_ = {page, field, std::min({page->forms.caret, page->forms.anchor, page->forms.value(field).size()}), {}};
        }
        if (text != composed_.text) {
            if (!tell("compositionupdate", text)) return true;
            if (!composingIn(page.get(), field)) return composed_ = {}, true;
            const size_t from = composed_.at, to = from + composed_.text.size();
            composed_.text = text;
            edit([&](TextEditState& e) {
                if (to > from) e.anchor = from, e.cursor = to;   // (else what's selected goes for it)
                if (text.empty()) e.deleteSelection();
                else e.insert(text);
            }, EditKind::Insert, "insertCompositionText", &text);
            // (A field with room for less has only the first of it.)
            while (cutShort(page.get(), field)) {
                while (composed_.text.size() > 1 && (static_cast<unsigned char>(composed_.text.back()) & 0xC0) == 0x80) composed_.text.pop_back();
                composed_.text.pop_back();
            }
        }
        if (done || text.empty()) {
            composed_ = {};
            if (inputPage() == page.get() && page->forms.focused == field) (void)tell("compositionend", text);
        }
        return true;
    }

    void focusField(const web::Node* field, size_t caret) {
        Page* page = inputPage();
        if (!page) return;
        auto* from = const_cast<web::Node*>(page->forms.focused);
        keysFrom(field);
        page->forms.moveTo(field);
        node_->setRing(nullptr, nullptr);
        page->forms.anchor = page->forms.caret = std::min(caret, page->forms.value(field).size());
        if (page->script) page->script->focusMoved(from, const_cast<web::Node*>(field));
        XApplication::requestFocus(shared_from_this());
        if (auto* bus = XApplication::getBus()) {
            if (web::controlKind(field) == web::ControlKind::Password) {
                bus->Call("com.freebsdx.IME", static_cast<uint32_t>(fbx::shared::IMEOpcode::Deactivate), {}, [](const fbx::shared::XBusMessage&) {});
            } else {
                fbx::shared::IMEActivateRequest req{};
                bus->Call("com.freebsdx.IME", static_cast<uint32_t>(fbx::shared::IMEOpcode::Activate),
                          {reinterpret_cast<const uint8_t*>(&req), sizeof(req)}, [](const fbx::shared::XBusMessage&) {});
            }
        }
        changed();
    }

    // The keyboard to an editable box (where its caret is, the selection says).
    void focusHost(const web::Node* host) {
        Page* page = inputPage();
        if (!page) return;
        XApplication::requestFocus(shared_from_this());
        if (page->forms.focused == host) return;
        auto* from = const_cast<web::Node*>(page->forms.focused);
        keysFrom(host);
        page->forms.moveTo(host);
        node_->setRing(nullptr, nullptr);
        if (page->script) page->script->focusMoved(from, const_cast<web::Node*>(host));
        if (auto* bus = XApplication::getBus()) {
            fbx::shared::IMEActivateRequest req{};
            bus->Call("com.freebsdx.IME", static_cast<uint32_t>(fbx::shared::IMEOpcode::Activate),
                      {reinterpret_cast<const uint8_t*>(&req), sizeof(req)}, [](const fbx::shared::XBusMessage&) {});
        }
        changed();
    }
    // Something typed in one, pasted or deleted: done to the page, by way of its scripts.
    // In the field typed into: the page's scripts hear of it first.
    void pasteInField(const std::string& pasted) {
        Page* page = inputPage();
        const web::Node* field = page ? page->forms.focused : nullptr;
        if (!field || pasted.empty()) return;
        if (page->script) {
            const bool go_on = page->script->pasting(const_cast<web::Node*>(field), pasted);
            if (dirtied(page)) node_->frameChanged();
            changed();
            if (!go_on || page->forms.focused != field) return;
        }
        edit([&](TextEditState& e) { e.insert(pasted); }, EditKind::Boundary, "insertFromPaste");
    }
    void write(Page* page, const web::Node* host, const char* type, const std::string& data = {}, size_t back = 0, const std::string& html = {}) {
        if (!page->script || page->forms.focused != host) return;
        (void)page->script->edit(const_cast<web::Node*>(host), type, data, back, html);
        if (dirtied(page)) node_->frameChanged();
        changed();
        node_->revealCaret();
    }
    // The text before the caret, in its text node.
    [[nodiscard]] std::string beforeCaret() {
        const auto s = node_->pageSelection();
        return s && s->focus && s->focus->type == web::NodeType::Text ? s->focus->data.substr(0, s->focus_at) : std::string{};
    }
    // A key in one (its scripts have had it): what's typed goes in at the caret; the arrows, Home
    // and End move it, with Shift selecting.
    bool editorKey(Page* page, const web::Node* host, const fbx::shared::InputMessage& event) {
        if (event.type_ == fbx::shared::InputEventType::ImePreedit) {
            if (!ime_text_.take(event)) return true;
            node_->setComposing(ime_text_.text());
            return true;
        }
        if (event.type_ == fbx::shared::InputEventType::ImeCommit) {
            if (!ime_text_.take(event) || ime_text_.text().empty()) return true;
            node_->setComposing({});
            const std::string before = beforeCaret();
            const size_t from = ime_text_.replaceFrom(before, before.size());
            const size_t chars = static_cast<size_t>(std::count_if(before.begin() + static_cast<ptrdiff_t>(from), before.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
            write(page, host, "insertText", ime_text_.text(), node_->hasSelection() ? 0 : chars);
            return true;
        }
        if (event.type_ == fbx::shared::InputEventType::ImeQuery) {
            if (auto* bus = XApplication::getBus()) {
                const auto [x, y, h] = node_->caretInWindow();
                sayToIme(*bus, beforeCaret(), event.value_a_, x, y, h);
            }
            return true;
        }
        if (event.type_ != fbx::shared::InputEventType::KeyPress || event.value_b_ == 0) return event.type_ == fbx::shared::InputEventType::KeyPress;
        if (event.modifiers_ & (4u | 8u)) return false;
        const bool shift = event.modifiers_ & 1u, ctrl = event.modifiers_ & 2u;
        switch (event.value_a_) {
            case 1: blur(); return true;   // Esc
            case 102: case 103: case 105: case 106: case 107: case 108:
                node_->moveCaret(page, host, event.value_a_, shift, ctrl);
                return true;
            case 104: case 109: return scrollKey(host, event);   // Page Up and Down
            case 28: case 96: write(page, host, shift ? "insertLineBreak" : "insertParagraph"); return true;
            case 14: case 111: {
                const bool back = event.value_a_ == 14;
                if (!ctrl) { write(page, host, back ? "deleteContentBackward" : "deleteContentForward"); return true; }
                if (!node_->hasSelection()) node_->moveCaret(page, host, back ? 105 : 106, true, true);   // a word
                write(page, host, back ? "deleteWordBackward" : "deleteWordForward");
                return true;
            }
            default: break;
        }
        if (ctrl) {
            constexpr int kZ = 44, kY = 21, kX = 45, kV = 47, kB = 48, kI = 23, kU = 22;
            if (event.value_a_ == kZ || event.value_a_ == kY) write(page, host, event.value_a_ == kZ && !shift ? "historyUndo" : "historyRedo");
            else if (!shift && (event.value_a_ == kB || event.value_a_ == kI || event.value_a_ == kU))
                write(page, host, event.value_a_ == kB ? "formatBold" : event.value_a_ == kI ? "formatItalic" : "formatUnderline");
            else if (event.value_a_ == kX && node_->hasSelection()) {
                if (browser_->copyFrom(page, host, true, node_->selectedText(), node_->selectedHtml())) write(page, host, "deleteByCut");
            } else if (event.value_a_ == kV) {
                if (auto* bus = XApplication::getBus()) {
                    std::weak_ptr<Element> self = shared_from_this();
                    Clipboard::getString(*bus, [this, self, host, shift](const std::string& pasted) {   // (with Shift: only the text)
                        if (!self.lock() || pasted.empty()) return;
                        if (Page* in = inputPage(); in && in->forms.focused == host) write(in, host, "insertFromPaste", pasted, 0, shift ? std::string{} : copiedHtml(pasted));
                    });
                }
            } else return false;
            return true;
        }
        if (event.char_value_ > 0) write(page, host, "insertText", utf8Of(static_cast<char32_t>(event.char_value_)));
        return true;
    }

    void blur() {
        Page* page = inputPage();
        if (!page || !page->forms.focused) return;
        auto* from = const_cast<web::Node*>(page->forms.focused);
        page->forms.moveTo(nullptr);
        node_->setRing(nullptr, nullptr);
        if (page->script) page->script->focusMoved(from, nullptr);
        if (auto* bus = XApplication::getBus())
            bus->Call("com.freebsdx.IME", static_cast<uint32_t>(fbx::shared::IMEOpcode::Deactivate), {}, [](const fbx::shared::XBusMessage&) {});
        changed();
    }

    // A double-click's word in a field: the letters round the caret (or the spaces, or the mark).
    static void wordAt(TextEditState& e) {
        const auto word = [&](size_t i) { const unsigned char c = static_cast<unsigned char>(e.text[i]); return c >= 0x80 || std::isalnum(c) || c == '_'; };
        size_t b = std::min(e.cursor, e.text.size()), z = b;
        if (z < e.text.size() && word(z)) {
            while (b > 0 && word(b - 1)) --b;
            while (z < e.text.size() && word(z)) ++z;
        } else if (z < e.text.size() && e.text[z] != '\n') {
            z = e.nextIndex(z);
        } else if (b > 0 && word(b - 1)) {
            while (b > 0 && word(b - 1)) --b;
        }
        e.anchor = b;
        e.cursor = z;
    }

    // An edit to the focused field, through the toolkit's own editing rules.
    template <typename F>
    void edit(F&& f, EditKind kind = EditKind::Boundary, const char* what = nullptr, const std::string* data = nullptr) {
        Page* page = inputPage();
        if (!page || !web::isTypedInto(web::controlKind(page->forms.focused))) return;
        const web::Node* field = page->forms.focused;
        TextEditState e;
        e.text = page->forms.value(field);
        e.cursor = std::min(page->forms.caret, e.text.size());
        e.anchor = std::min(page->forms.anchor, e.text.size());
        const EditSnapshot was{e.text, e.cursor, e.anchor};
        f(e);
        const size_t at = e.cursor;
        web::keepToLimit(field, was.text, e.text, e.cursor);
        if (e.cursor != at) e.anchor = e.cursor;
        const bool really = was.text != e.text;
        if (really) {
            const bool kept = remember(page, field, was, kind);
            page->forms.setValue(field, e.text);
            if (kept) undo_.left = page->forms.value(field);
        } else if (was.cursor != e.cursor || was.anchor != e.anchor) {
            undo_.last = EditKind::Boundary;                 // (the caret moved: what's typed now is another step)
        }
        page->forms.caret = std::min(e.cursor, page->forms.value(field).size());
        page->forms.anchor = std::min(e.anchor, page->forms.value(field).size());
        if (really && page->script) {
            const web::Typed did = web::typedInto(was.text, was.cursor, e.text);
            page->script->typed(const_cast<web::Node*>(field), was.text, what ? what : did.type, data ? *data : did.data);
        }
        changed();
    }

    // What can be undone, in the field typed in last: with another field, or once a script has
    // put something else in it, there's nothing. A password's isn't kept.
    struct Undo {
        std::weak_ptr<Page> page;
        const web::Node* field = nullptr;
        std::string left;                                    // what's in it since the last edit
        UndoHistory history;
        EditKind last = EditKind::Boundary;
    };
    Undo undo_;
    [[nodiscard]] bool undoIsOf(Page* page, const web::Node* field) const {
        return undo_.field == field && undo_.page.lock().get() == page && undo_.left == page->forms.value(field);
    }
    bool remember(Page* page, const web::Node* field, const EditSnapshot& was, EditKind kind) {
        if (web::controlKind(field) == web::ControlKind::Password) return undo_ = {}, false;
        if (!undoIsOf(page, field)) {
            undo_ = {};
            undo_.page = inputShared();
            undo_.field = field;
        }
        if (kind != undo_.last || kind == EditKind::Boundary) undo_.history.push(was);
        undo_.last = kind;
        return true;
    }
    void undo(bool back) {
        Page* page = inputPage();
        const web::Node* field = page ? page->forms.focused : nullptr;
        if (!field || !undoIsOf(page, field)) return;
        const EditSnapshot now{undo_.left, page->forms.caret, page->forms.anchor};
        EditSnapshot out;
        if (!(back ? undo_.history.undo(now, out) : undo_.history.redo(now, out))) return;
        page->forms.setValue(field, out.text);
        undo_.left = page->forms.value(field);
        undo_.last = EditKind::Boundary;
        page->forms.caret = std::min(out.cursor, undo_.left.size());
        page->forms.anchor = std::min(out.anchor, undo_.left.size());
        if (page->script) page->script->typed(const_cast<web::Node*>(field), now.text, back ? "historyUndo" : "historyRedo", {});
        changed();
    }

    bool press_taken_ = false;   // the button that's down was pressed on an open list, not on the page
    // A click that does something to a control (its press already took the focus).
    void activate(const web::Node* control) {
        Page* page = inputPage();
        if (!page) return;

        switch (web::controlKind(control)) {
            case web::ControlKind::Checkbox:
            case web::ControlKind::Radio:
                if (!page->script) page->forms.activate(control);   // (else its click did)
                changed();
                break;
            case web::ControlKind::Select:
                node_->openSelect(control, page);
                XApplication::requestFocus(shared_from_this());
                changed();
                break;
            case web::ControlKind::Submit:
            case web::ControlKind::Image:
                submit(web::formOwner(control), control);
                break;
            case web::ControlKind::File: browser_->chooseFile(inputShared(), control); break;
            case web::ControlKind::Color: browser_->chooseColour(inputShared(), control); break;
            case web::ControlKind::Reset:
                if (const web::Node* form = web::formOwner(control)) {
                    if (page->script) page->script->reset(const_cast<web::Node*>(form));
                    else page->forms.reset(form);
                    changed();
                }
                break;
            default: break;
        }
    }

    // Enter in a field: its form's first submit button, or the form alone if that's allowed.
    void submitFrom(const web::Node* field) {
        const web::Node* form = web::formOwner(field);
        if (!form) return;
        if (const web::Node* button = web::defaultButton(form)) {
            if (!web::isDisabled(button)) submit(form, button);
            return;
        }
        if (web::implicitSubmissionAllowed(form)) submit(form, nullptr);
    }

    void submit(const web::Node* form, const web::Node* submitter) {
        Page* page = inputPage();
        if (!page || !form) return;
        if (page->script && !page->script->submit(const_cast<web::Node*>(form), const_cast<web::Node*>(submitter))) {
            if (dirtied(page)) changed();
            return;
        }
        if (page != node_->page()) {
            // A frame's: the frame goes to what it answers (or the window, by its target).
            auto sent = web::submitForm(form, submitter, page->forms, page->base, page->charset);
            const web::Node* iframe = node_->frameOf(page);
            if (!sent || !iframe) return;
            std::string target;
            if (submitter && submitter->attr("formtarget")) target = *submitter->attr("formtarget");
            else if (const std::string* t = form->attr("target")) target = *t;
            Browser* browser = browser_;
            if (target == "_top" || target == "_parent" || target == "_blank")
                XApplication::post([browser, sent = std::move(*sent)] { browser->submit(sent); });
            else
                XApplication::post([browser, iframe, sent = std::move(*sent)] { browser->submitFrame(iframe, sent); });
            return;
        }
        auto sub = web::submitForm(form, submitter, page->forms, page->base, page->charset);
        if (!sub) return;
        browser_->submitAt(*page, form, submitter, std::move(*sub), true);
    }

    // Where the keys go on from: Tab to the next stop, and the arrows in the boxes it's in.
    void keysFrom(const web::Node* n) {
        tab_from_ = n;
        keys_in_boxes_ = node_->outFrom(n);
    }
    // The arrows, Space, Page Up and Down, Home and End, as they scroll. (Not with Ctrl or Alt:
    // those are shortcuts. Shift: Space back.)
    static bool isScrollKey(const fbx::shared::InputMessage& event) {
        const int k = event.value_a_;
        if (event.type_ != fbx::shared::InputEventType::KeyPress || event.value_b_ == 0 || (event.modifiers_ & (2u | 4u | 8u))) return false;
        return k == 57 || (k >= 102 && k <= 109 && !(event.modifiers_ & 1u));
    }
    // One of them, with the keyboard on `n` (none: where the page was last pressed): the box
    // around it scrolls, and at its end what that's in.
    bool scrollKey(const web::Node* n, const fbx::shared::InputMessage& event) {
        if (!isScrollKey(event) || !node_->page()) return false;
        return node_->keyBoxes(n ? node_->outFrom(n) : keys_in_boxes_, event.value_a_, event.modifiers_ & 1u) || event.value_a_ == 57;
    }

    // Tab and Shift+Tab: the next link, button or field; past the last, the window's own.
    void focusNext(int direction) {
        if (goToStop(direction > 0)) return;
        keysTo(nullptr);
        blur();
        keysFrom(nullptr);
        XApplication::moveFocus(direction > 0);
    }

    // To the next stop from where the keyboard is, into frames and out of them. False: none left.
    bool goToStop(bool forward) {
        std::shared_ptr<Page> page = inputShared();
        if (!page || !page->doc) return false;
        const web::Node* from = page->forms.focused ? page->forms.focused : tab_from_;
        for (int moves = 0; moves < 1000; ++moves) {   // (a page of nothing but empty frames)
            const auto shown = node_->shownIn(page.get());
            const auto stops = web::tabStops(page->doc->root(), page->forms, [&](const web::Node* n) { return shown.contains(n); },
                                             [&](const web::Node* n) { return node_->scrollsByKey(n); });
            const web::Node* to = web::nextTabStop(stops, page->doc->root(), from, forward);
            if (!to) {
                const web::Node* iframe = node_->frameOf(page.get());
                std::shared_ptr<Page> out = iframe ? node_->parentOf(page.get()) : nullptr;
                if (!out || !out->doc) return false;
                page = std::move(out);
                from = iframe;
                continue;
            }
            if (to->isHtml("iframe")) {
                if (std::shared_ptr<Page> in = node_->framePage(to); in && in->doc) {
                    page = std::move(in);
                    from = nullptr;
                } else {
                    from = to;
                }
                continue;
            }
            keysTo(page.get() == node_->page() ? nullptr : page);
            focusStop(page, to);
            return true;
        }
        return false;
    }
    std::shared_ptr<Page> inputShared() {
        const Page* p = inputPage();
        for (const auto& [iframe, child] : node_->framePages())
            if (child.get() == p) return child;
        return node_->sharedPage();
    }

    // The keyboard to `n`, by a key: a field takes what's typed, anything else has the ring.
    void focusStop(const std::shared_ptr<Page>& page, const web::Node* n) {
        if (web::isTypedInto(web::controlKind(n))) {
            focusField(n, page->forms.value(n).size());
        } else if (web::controlKind(n) == web::ControlKind::None && web::editingHost(n) == n) {
            focusHost(n);
            if (node_->selectionHost() != n) node_->caretAtStart(n, page.get() == node_->page() ? nullptr : node_->frameOf(page.get()));
        } else {
            auto* from = const_cast<web::Node*>(page->forms.focused);
            keysFrom(n);
            page->forms.moveTo(n);
            node_->setRing(page, n);
            if (page->script) page->script->focusMoved(from, const_cast<web::Node*>(n));
            if (auto* bus = XApplication::getBus())
                bus->Call("com.freebsdx.IME", static_cast<uint32_t>(fbx::shared::IMEOpcode::Deactivate), {}, [](const fbx::shared::XBusMessage&) {});
            changed();
        }
        node_->reveal(page.get(), n);
    }

    // The keyboard to a control that was pressed (no ring: it wasn't by a key).
    void holdControl(const std::shared_ptr<Page>& page, const web::Node* n) {
        if (!page || page->forms.focused == n) return;
        auto* from = const_cast<web::Node*>(page->forms.focused);
        keysFrom(n);
        page->forms.moveTo(n);
        node_->setRing(nullptr, nullptr);
        if (page->script) page->script->focusMoved(from, const_cast<web::Node*>(n));
        XApplication::requestFocus(shared_from_this());
        if (auto* bus = XApplication::getBus())
            bus->Call("com.freebsdx.IME", static_cast<uint32_t>(fbx::shared::IMEOpcode::Deactivate), {}, [](const fbx::shared::XBusMessage&) {});
        changed();
    }

    // A slider held by the pointer: it goes where that is, and its page hears each step
    // (`input`); let go, `change` if it's somewhere else than it was.
    struct Slide {
        std::weak_ptr<Page> page;
        const web::Node* node = nullptr;
        std::string was;
    } slide_;
    void slideFrom(const std::shared_ptr<Page>& page, const web::Node* n, float x) {
        if (!page) return;
        slide_ = {page, n, page->forms.value(n)};
        slideTo(x);
    }
    void slideTo(float x) {
        const std::shared_ptr<Page> page = slide_.page.lock();
        const auto at = page ? node_->placeOf(page.get(), slide_.node) : std::nullopt;
        if (!at || web::isDisabled(slide_.node)) return;
        const float half = std::min(8.0f, at->first.w / 2), way = at->first.w - 2 * half;   // (its handle's middle, end to end)
        setSlider(page.get(), slide_.node, web::sliderValue(slide_.node, way > 0 ? (x - at->first.x - half) / way : 0));
    }
    void slideEnd() {
        const Slide s = std::exchange(slide_, {});
        const std::shared_ptr<Page> page = s.page.lock();
        if (!page || !s.node || !page->script || page->forms.value(s.node) == s.was) return;
        page->script->change(const_cast<web::Node*>(s.node));
        if (dirtied(page.get())) changed();
    }
    bool setSlider(Page* page, const web::Node* n, const std::string& value) {
        if (page->forms.value(n) == value) return false;
        page->forms.setValue(n, value);
        if (page->script) {
            page->script->input(const_cast<web::Node*>(n));
            (void)dirtied(page);
        }
        if (page != node_->page()) node_->frameChanged();
        changed();
        return true;
    }

    // A key on what has the ring: Enter and Space press it, the arrows go through a group of
    // radio buttons and open a list, Esc lets go of it. Else false: the keys scroll.
    bool keyOn(Page* page, const web::Node* n, const fbx::shared::InputMessage& event) {
        constexpr int kEsc = 1, kEnter = 28, kPadEnter = 96, kSpace = 57, kUp = 103, kDown = 108, kLeft = 105, kRight = 106;
        if (event.type_ != fbx::shared::InputEventType::KeyPress || event.value_b_ == 0) return false;
        if (event.modifiers_ & (4u | 8u)) return false;
        const int key = event.value_a_;
        const web::ControlKind kind = web::controlKind(n);
        if (key == kEsc) {
            blur();
            return true;
        }
        const auto shown = node_->shownIn(page);
        if ((key == kUp || key == kDown || key == kLeft || key == kRight) && kind == web::ControlKind::Radio) {
            const web::Node* to = web::nextRadio(page->doc->root(), n, key == kDown || key == kRight, [&](const web::Node* c) { return shown.contains(c); });
            if (!to) return true;
            if (const std::shared_ptr<Page> in = inputShared(); in.get() == page) focusStop(in, to);
            pressByKey(page, to, event.modifiers_);
            return true;
        }
        if (kind == web::ControlKind::Range) {   // the arrows a step, Page Up and Down more, Home and End to its ends
            constexpr int kHome = 102, kEnd = 107, kPageUp = 104, kPageDown = 109;
            const int steps = key == kUp || key == kRight ? 1 : key == kDown || key == kLeft ? -1 : key == kPageUp ? web::sliderPage(n) : key == kPageDown ? -web::sliderPage(n) : 0;
            if (steps || key == kHome || key == kEnd) {
                if (web::isDisabled(n)) return true;
                const std::string to = steps ? web::sliderMoved(n, page->forms.value(n), steps) : web::sliderValue(n, key == kEnd ? 1.0f : 0.0f);
                if (setSlider(page, n, to) && page->script) {
                    page->script->change(const_cast<web::Node*>(n));
                    if (dirtied(page)) changed();
                }
                return true;
            }
        }
        if ((key == kUp || key == kDown) && kind == web::ControlKind::Select) {
            node_->openSelect(n, page);
            changed();
            return true;
        }
        const bool enter = key == kEnter || key == kPadEnter;
        if (!enter && key != kSpace) return false;
        const bool link = (n->isHtml("a") || n->isHtml("area")) && n->attr("href");
        if (link && !enter) return false;                 // (Space scrolls)
        if (kind == web::ControlKind::None && !link && !n->isHtml("summary")) return false;   // (its scripts have had the key)
        if (event.value_b_ == 2 || !shown.contains(n)) return true;      // (held down: once; hidden since: not at all)
        if (enter && (kind == web::ControlKind::Checkbox || kind == web::ControlKind::Radio)) submitFrom(n);
        else pressByKey(page, n, event.modifiers_);
        return true;
    }

    // What a click on it does: its scripts hear of one, and may cancel the rest.
    void pressByKey(Page* page, const web::Node* n, uint32_t modifiers) {
        g_last_activation = std::chrono::steady_clock::now();
        page->activated = true;
        if (page->script) {
            float x = 0, y = 0;
            if (page == node_->page()) {
                if (const auto at = node_->placeOf(page, n)) x = at->first.x + at->first.w / 2, y = at->first.y + at->first.h / 2;
            } else if (const auto r = node_->frameRectOf(page, n)) {
                x = r->x + r->w / 2, y = r->y + r->h / 2;
            }
            page->script->setModifiers(modifiers);
            const bool go_on = page->script->click(const_cast<web::Node*>(n), x, y);
            if (dirtied(page)) changed();
            if (!go_on || inputPage() != page) return;
        }
        if (const std::string* href = n->isHtml("a") || n->isHtml("area") ? n->attr("href") : nullptr) {
            if (page == node_->page()) {
                LinkOn link;
                readLink(n, link);
                followLink(link, modifiers);
            } else followInFrame(node_->frameOf(page), n, web::resolveUrl(page->base, *href));
        } else if (web::controlKind(n) != web::ControlKind::None) {
            activate(n);
        } else if (browser_ && page == node_->page() && browser_->toggleDetails(const_cast<web::Node*>(n))) {
            changed();
        }
    }

    std::shared_ptr<RenderWebPage> node_;
    Browser* browser_;
    LinkOn pressed_, released_;   // the link pressed on, and the one let go on
    const web::Node* pressed_control_ = nullptr;
    size_t line_caret_ = std::string::npos;   // where Up or Down left the caret, and how far along they go
    float line_x_ = -1;
    const web::Node* tab_from_ = nullptr;   // what Tab goes on from (only compared: it may be gone)
    std::vector<const web::Node*> keys_in_boxes_;   // and all that's in (the same)
    // Selecting text: the button's down and dragging; and the presses counted (a double
    // and a triple click: near each other in place and time).
    RenderWebPage::BarDrag bar_drag_;   // a scrolling box's bar, held
    bool selecting_text_ = false;
    const web::Node* selecting_field_ = nullptr;   // a drag in this field
    int told_key_ = 0;                             // the page has heard of this one (offerKey)
    int clicks_ = 0;
    std::chrono::steady_clock::time_point last_press_{};
    float last_press_x_ = 0, last_press_y_ = 0;
};

static std::weak_ptr<WebPageElement> g_page_element;   // the page in the window, for the keyboard

class WebPageWidget : public Widget {
public:
    WebPageWidget(std::shared_ptr<RenderWebPage> node, Browser* browser) : node_(std::move(node)), browser_(browser) {}
    [[nodiscard]] std::shared_ptr<Element> createElement() noexcept override {
        auto made = std::make_shared<WebPageElement>(shared_from_this(), node_, browser_);
        g_page_element = made;
        return made;
    }

private:
    std::shared_ptr<RenderWebPage> node_;
    Browser* browser_;
};

// What was asked for on the command line: an address, or a local file.
std::string startingAddress(const std::string& arg) {
    const web::Url parsed = web::parseUrl(arg);
    std::error_code ec;
    if (parsed.scheme.empty() || parsed.scheme == "file") {
        const fs::path path = parsed.scheme == "file" ? fs::path(percentDecoded(parsed.path)) : fs::path(arg);
        if (fs::is_regular_file(path, ec)) {
            const fs::path absolute = fs::absolute(path, ec).lexically_normal();
            g_local_root = ::open(absolute.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            g_local_root_path = absolute.parent_path().string();
            if (!g_local_root_path.ends_with('/')) g_local_root_path += '/';
            // (Its query and fragment kept: a test page told what to do by them.)
            return "file://" + absolute.string() + (parsed.has_query ? "?" + parsed.query : "") + (parsed.has_fragment ? "#" + parsed.fragment : "");
        }
    }
    return arg;
}

XBusClient* g_xbus = nullptr;   // the UI thread's connection, once it's up

// Asks the shell to open the page in the Browser's other engine. The Browser starts
// Chromium for a "chromium:" target; the shell only launches, it doesn't trust us more.
void openInChromium(const std::string& url) {
    const web::Url u = web::parseUrl(url);
    if (!g_xbus || (u.scheme != "http" && u.scheme != "https" && u.scheme != "file")) return;
    // A local file goes as its path, which is what the launcher takes for files.
    const std::string target = "chromium:" + (u.scheme == "file" ? percentDecoded(u.path) : url);
    fbx::shared::ShellLaunchRequest req{};
    std::strncpy(req.app_id_, "com.freebsdx.browser", sizeof(req.app_id_) - 1);
    // One too long for the message goes beside it, in shared memory (as a long path does
    // from Files): a video's page, or a link with what it was followed from, easily is.
    // (The shell reads up to 8 KiB of it: core/xshell/src/shell_broadcast.cc.)
    constexpr size_t kMost = 8192;
    std::optional<fbx::xserver::UniqueFd> beside;
    if (target.size() < sizeof(req.file_path_)) {
        std::memcpy(req.file_path_, target.data(), target.size());
    } else {
        const int fd = target.size() < kMost ? shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600) : -1;
        // (Sized first: a write past a shared memory object's end doesn't grow it.)
        if (fd < 0 || ::ftruncate(fd, static_cast<off_t>(target.size())) != 0 ||
            ::pwrite(fd, target.data(), target.size(), 0) != static_cast<ssize_t>(target.size())) {
            if (fd >= 0) ::close(fd);
            // Said on the page, for a few seconds (the window's title, where it used to be
            // put, isn't looked at, and kept saying it afterwards). In the desktop's language:
            // the toast translates what it's given.
            fbx::xkit::Toast::show("This address is too long to hand to Chromium", 4000);
            return;
        }
        beside.emplace(fd);
    }
    g_xbus->Call("com.freebsdx.Shell", static_cast<uint32_t>(fbx::shared::ShellOpcode::LaunchWithFile),
                 {reinterpret_cast<const uint8_t*>(&req), sizeof(req)}, {}, std::move(beside));
}

}  // namespace

// The viewer, for xwebview's own main and for the Browser app's.
int webViewMain(int argc, char** argv) {
    // An exception nothing caught ends the app (the UI loop is noexcept): say which, so a
    // crash report has more to go on than SIGABRT.
    std::set_terminate([] {
        if (const std::exception_ptr e = std::current_exception()) {
            try {
                std::rethrow_exception(e);
            } catch (const std::exception& x) {
                std::fprintf(stderr, "[browser] uncaught %s: %s\n", typeid(x).name(), x.what());
            } catch (const web::js::Terminated& t) {
                std::fprintf(stderr, "[browser] a script stopped outside a task: %s\n", t.why.c_str());
            } catch (const web::js::Thrown&) {
                std::fprintf(stderr, "[browser] a script's exception got out of its task\n");
            } catch (...) {
                const std::type_info* type = abi::__cxa_current_exception_type();
                std::fprintf(stderr, "[browser] uncaught %s\n", type ? type->name() : "exception of another kind");
            }
        }
        std::abort();
    });
    std::string arg;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--open") continue;
        arg = argv[i];
        break;
    }
    const std::string start = arg.empty() ? std::string{} : startingAddress(arg);

    auto node = std::make_shared<RenderWebPage>();
    static Browser browser(node);

    auto address = std::make_shared<TextInputWidget>();
    address->setPlaceholder(fbx::xkit::tr("Address"));
    address->setFontSize(textSize(TextRole::Body));
    address->setPadding(6);
    address->setOnSubmit([](const std::string& text) {
        const int picked = browser.suggestion();
        // The page has the keyboard from here on, as in other browsers: Tab goes to its first link.
        if (const auto page = g_page_element.lock()) XApplication::requestFocus(page);
        browser.go(picked >= 0 && static_cast<size_t>(picked) < browser.suggestions().size()
                       ? browser.suggestions()[static_cast<size_t>(picked)].url : text);
    });
    address->setOnChanged([](const std::string& text) { browser.typed(text); });
    browser.setAddressField(address);

    auto toolbar = std::make_shared<FlexRow>();
    toolbar->setFixedSize(0, kToolbarHeight - kTabRowHeight);
    toolbar->setPadding(6);
    toolbar->setGap(6);
    toolbar->setCrossAxisAlignment(CrossAxisAlignment::Center);
    // Only its icon till the pointer's over it (then the theme's hover, round), as Chrome's.
    const auto seamless = [](const std::shared_ptr<ButtonWidget>& b, float radius) {
        b->setBackgroundColor(fbx::xkit::kTransparent);
        b->setBorderRadius(radius);
    };
    const auto button = [&toolbar, &seamless](const std::string& label, float width, std::function<void()> action) {
        auto b = std::make_shared<ButtonWidget>(label, std::move(action));
        b->setFixedSize(width, 30);
        seamless(b, 15);
        toolbar->addChild(b);
        return b;
    };
    // Back, Forward, Reload and Home: icons, as in other browsers; a screen reader has their names.
    const auto go_back = button(ICON_ARROW_LEFT, kNavButtonWidth, [] { browser.back(); });
    go_back->setAccessibilityLabel(fbx::xkit::tr("Back"));
    const auto go_forward = button(ICON_ARROW_RIGHT, kNavButtonWidth, [] { browser.forward(); });
    go_forward->setAccessibilityLabel(fbx::xkit::tr("Forward"));
    button(ICON_REFRESH, kNavButtonWidth, [] { browser.reload(); })->setAccessibilityLabel(fbx::xkit::tr("Reload"));
    button(ICON_HOME, kNavButtonWidth, [] { browser.home(); })->setAccessibilityLabel(fbx::xkit::tr("Home"));
    address->setFixedSize(0, 30);   // (as wide as the buttons leave it)
    // The zoom, when it isn't 100%: at the address field's right end, as in Edge; a click
    // puts it back to 100%.
    static auto zoom_badge = std::make_shared<ButtonWidget>("100%", [] { browser.zoomReset(); });
    zoom_badge->setFixedSize(56, 24);
    zoom_badge->setFontSize(textSize(TextRole::Body));
    zoom_badge->setStackAnchor(StackAnchor::TopRight);
    zoom_badge->setMargin(3, 3 + 28 + 2, 0, 0);
    zoom_badge->setVisibility(false);
    // The page has the camera: said beside the zoom for as long as it does; a click takes it away.
    static auto camera_badge = std::make_shared<ButtonWidget>(ICON_CAMERA, [] { browser.stopCamera(true); });
    camera_badge->setFixedSize(32, 24);
    camera_badge->setBackgroundColor(ThemeRole::Danger);
    camera_badge->setAccessibilityLabel(fbx::xkit::tr("This page is using the camera: stop it"));
    camera_badge->setStackAnchor(StackAnchor::TopRight);
    camera_badge->setMargin(3, 3 + 28 + 2 + 56 + 2, 0, 0);
    camera_badge->setVisibility(false);
    address->setFlexGrow(1.0f);   // (in a row of its own: a stack gives no more than the text needs)
    auto address_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{address});
    address_row->setFlexGrow(1.0f);
    // The star: this page kept as a favourite or not (Ctrl+D), as in Edge.
    static auto star = std::make_shared<ButtonWidget>("☆", [] { browser.toggleBookmark(); });
    star->setFixedSize(28, 24);
    seamless(star, 12);
    star->setFontSize(textSize(TextRole::Subtitle));
    star->setStackAnchor(StackAnchor::TopRight);
    star->setMargin(3, 3, 0, 0);
    star->setAccessibilityLabel(fbx::xkit::tr("Add this page to favourites"));
    auto address_area = std::make_shared<StackWidget>(std::vector<std::shared_ptr<Widget>>{address_row, zoom_badge, camera_badge, star});
    address_area->setFixedSize(0, 30);
    address_area->setFlexGrow(1.0f);
    toolbar->addChild(address_area);
    button("↓", kNavButtonWidth, [] { browser.showDownloads(!browser.downloadsOpen()); })   // Downloads (Ctrl+J)
        ->setAccessibilityLabel(fbx::xkit::tr("Downloads"));
    // The main menu, at the right end as Chromium's ⋮: what the Browser can do, in one place.
    // (Favourites, History and Settings are the panel's three parts: Ctrl+Shift+O, Ctrl+H.)
    button(ICON_MORE_VERTICAL, kNavButtonWidth, [] {
        const auto panel = [](Browser::Library which) {
            return [which] { XApplication::post([which] { browser.showLibrary(which); }); };
        };
        std::vector<MenuItem> items;
        items.push_back({"New tab", [] { XApplication::post([] { browser.newTab(); }); }});
        items.push_back(MenuItem::sep());
        items.push_back({"Favourites", panel(Browser::Library::Favourites)});
        items.push_back({"History", panel(Browser::Library::History)});
        items.push_back({"Downloads", [] { XApplication::post([] { browser.showDownloads(true); }); }});
        items.push_back(MenuItem::sep());
        items.push_back({"Zoom in", [] { XApplication::post([] { browser.zoomStep(1); }); }});
        items.push_back({"Zoom out", [] { XApplication::post([] { browser.zoomStep(-1); }); }});
        items.push_back({"Reset zoom", [] { XApplication::post([] { browser.zoomReset(); }); }});
        items.push_back(MenuItem::sep());
        items.push_back({"Find on page", [] { XApplication::post([] { if (browser.on_find) browser.on_find(); }); }});
        items.push_back({"Print…", [] { XApplication::post([] { browser.print(); }); }});
        items.push_back(MenuItem::sep());
        items.push_back({"Settings", panel(Browser::Library::Settings)});
        items.push_back({"Open in Chromium", [] { openInChromium(browser.currentUrl()); }});
        int window_w = 0, window_h = 0;
        XApplication::windowSize(window_w, window_h);
        Menu::showBelow({static_cast<float>(window_w) - 6 - kNavButtonWidth, kTabRowHeight + 7, kNavButtonWidth, 30}, std::move(items));
    })->setAccessibilityLabel(fbx::xkit::tr("Menu"));

    // The toolbar is the window's title bar too: some of it to move the window by, and
    // room for the window's buttons (how much is known once the window's there).
    XApplication::setTitleBar(kTabRowHeight);

    auto page = std::make_shared<WebPageWidget>(node, &browser);
    auto scroll = std::make_shared<ScrollViewWidget>(page);
    scroll->setWheelInside(true);   // (the page's scripts may take it)

    // The tabs: the group's titles from the compositor, asked for again every second and
    // after each change (it tells no one yet).
    static auto tabs = std::make_shared<TabStrip>();
    static std::function<void()> refresh_tabs;
    refresh_tabs = [] {
        fbx::xkit::listTabs([](std::optional<fbx::xkit::TabGroup> got) {
            if (!got || got->titles.empty()) return;
            for (std::string& title : got->titles)
                if (title.empty()) title = fbx::xkit::tr("Loading...");   // (none yet: its page is coming)
            if (got->shown == tabs->shown && got->titles == tabs->titles && got->ids == tabs->ids) return;
            tabs->shown = std::min(got->shown, got->titles.size() - 1);
            tabs->titles = std::move(got->titles);
            tabs->ids = std::move(got->ids);
            XApplication::requestFrame();
        });
    };
    g_tabs_changed = [] { refresh_tabs(); };
    tabs->close = [](size_t i) {
        // The desktop does it, whichever it is and whatever its page is doing (and shows the
        // next first): this process is told to end when it's this one's. The only tab: the
        // window's closed.
        if (tabs->titles.size() <= 1) return browser.closeOnly();
        if (i < tabs->ids.size()) fbx::xkit::closeTab(tabs->ids[i], [](bool) { refresh_tabs(); });
    };
    tabs->add = [] { browser.newTab(); };
    // The right button on a tab. Closing the others: this process's own last, as it ends with it.
    tabs->menu = [](size_t i, float x, float y) {
        if (i >= tabs->ids.size()) return;
        const uint32_t id = tabs->ids[i];
        std::vector<MenuItem> items;
        items.push_back({"New tab", [] { XApplication::post([] { browser.newTab(); }); }});
        items.push_back({"Reopen closed tab", [] { XApplication::post([] { browser.reopenClosedTab(); }); }});
        items.push_back(MenuItem::sep());
        items.push_back({"Close tab", [id] {
            XApplication::post([id] {
                const auto at = std::ranges::find(tabs->ids, id);
                if (at != tabs->ids.end() && tabs->close) tabs->close(static_cast<size_t>(at - tabs->ids.begin()));
            });
        }});
        if (tabs->ids.size() > 1)
            items.push_back({"Close other tabs", [id] {
                XApplication::post([id] {
                    const uint32_t own = tabs->shown < tabs->ids.size() ? tabs->ids[tabs->shown] : 0;
                    for (const uint32_t other : tabs->ids)
                        if (other != id && other != own) fbx::xkit::closeTab(other, [](bool) { refresh_tabs(); });
                    if (own != id) fbx::xkit::closeTab(own, [](bool) {});
                });
            }});
        Menu::showBelow({x, y, 1, 1}, std::move(items));
    };
    tabs->move = [](size_t from, size_t to) {
        // Here at once, and in the group (each tab asks for its row again).
        auto& t = tabs->titles;
        if (from >= t.size() || to >= t.size()) return;
        std::string moved = std::move(t[from]);
        t.erase(t.begin() + static_cast<std::ptrdiff_t>(from));
        t.insert(t.begin() + static_cast<std::ptrdiff_t>(to), std::move(moved));
        if (tabs->ids.size() == t.size()) {
            const uint32_t id = tabs->ids[from];
            tabs->ids.erase(tabs->ids.begin() + static_cast<std::ptrdiff_t>(from));
            tabs->ids.insert(tabs->ids.begin() + static_cast<std::ptrdiff_t>(to), id);
        }
        if (tabs->shown == from) tabs->shown = to;
        else if (from < tabs->shown && to >= tabs->shown) --tabs->shown;
        else if (from > tabs->shown && to <= tabs->shown) ++tabs->shown;
        fbx::xkit::moveTab(static_cast<uint32_t>(from), static_cast<uint32_t>(to), tabsChanged);
    };
    fbx::aside([] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            XApplication::post([] { refresh_tabs(); });
        }
    });
    auto tab_row = std::make_shared<TabStripWidget>(tabs);
    tab_row->setFixedSize(0, kTabRowHeight);

    // Find on the page (Ctrl+F): a box over the page's top right, as in Edge — what to look
    // for, which match of how many, the one before, the next, and close.
    auto find_field = std::make_shared<TextInputWidget>();
    find_field->setPlaceholder(fbx::xkit::tr("Find on page"));
    find_field->setFontSize(textSize(TextRole::Body));
    find_field->setPadding(6);
    find_field->setFixedSize(220, 30);
    find_field->setOnChanged([](const std::string& text) { browser.find(text); });
    auto find_count = std::make_shared<TextWidget>("", textSize(TextRole::Body));
    auto find_count_box = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{find_count});
    find_count_box->setFixedSize(64, 30);
    find_count_box->setCrossAxisAlignment(CrossAxisAlignment::Center);
    find_count_box->setMainAxisAlignment(MainAxisAlignment::Center);
    static std::shared_ptr<FlexRow> find_box;   // (its frame: a line round it)
    auto find_row = std::make_shared<FlexRow>();
    find_row->setPadding(6);
    find_row->setGap(4);
    find_row->setBorderRadius(radius::card);
    find_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
    find_row->addChild(find_field);
    find_row->addChild(find_count_box);
    const auto close_find = [] {
        browser.endFind();
        find_box->setVisibility(false);
        XApplication::requestFocus(nullptr);   // (keys to the page again)
    };
    for (const auto& [label, says, action] : std::vector<std::tuple<const char*, const char*, std::function<void()>>>{
             {"\u2191", "Previous match", [] { browser.findStep(-1); }}, {"\u2193", "Next match", [] { browser.findStep(1); }},
             {"\u2715", "Close", close_find}}) {
        auto b = std::make_shared<ButtonWidget>(label, action);
        b->setAccessibilityLabel(fbx::xkit::tr(says));   // (an arrow has no sound)
        b->setFixedSize(30, 30);
        find_row->addChild(b);
    }
    find_box = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{find_row});
    find_box->setPadding(1);
    find_box->setBorderRadius(radius::card + 1.0f);   // (round the card, a line wide)
    find_box->setStackAnchor(StackAnchor::TopRight);
    find_box->setMargin(8, 24, 0, 0);
    find_box->setVisibility(false);
    const auto open_find = [find_field] {
        find_box->setVisibility(true);
        XApplication::focusWidget(find_field);
        find_field->selectAll();
        browser.find(find_field->text());
    };
    browser.on_find = open_find;   // (the right-click menu's Find on page)

    // Downloads, as in Edge: a list under the toolbar's ↓ (or Ctrl+J), each file with how
    // far it's come and what to do with it. The compositor keeps them: every tab's are here.
    static std::shared_ptr<FlexColumn> downloads_box;   // (its frame: a line round it)
    static std::shared_ptr<FlexColumn> downloads_panel;
    constexpr float kDownloadsWidth = 380;
    auto downloads_rows = std::make_shared<FlexColumn>();
    downloads_rows->setGap(8);
    auto downloads_title = std::make_shared<TextWidget>(fbx::xkit::tr("Downloads"), textSize(TextRole::Subtitle));
    downloads_title->setFlexGrow(1.0f);
    auto downloads_head = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{downloads_title});
    downloads_head->setCrossAxisAlignment(CrossAxisAlignment::Center);
    downloads_head->setGap(6);
    {
        auto folder = std::make_shared<ButtonWidget>(fbx::xkit::tr("Open folder"), [] {
            if (!browser.downloads().empty()) openDownload(browser.downloads().front().id, false);
        });
        folder->setFixedSize(100, 28);
        downloads_head->addChild(folder);
        auto close = std::make_shared<ButtonWidget>("✕", [] { browser.showDownloads(false); });
        close->setFixedSize(28, 28);
        downloads_head->addChild(close);
    }
    downloads_panel = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{downloads_head, downloads_rows});
    downloads_panel->setPadding(10);
    downloads_panel->setGap(10);
    downloads_panel->setBorderRadius(radius::card);
    downloads_panel->setFixedSize(kDownloadsWidth, 0);
    downloads_box = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{downloads_panel});
    downloads_box->setPadding(1);
    downloads_box->setBorderRadius(radius::card + 1.0f);
    downloads_box->setStackAnchor(StackAnchor::TopRight);
    downloads_box->setMargin(8, 24, 0, 0);
    downloads_box->setVisibility(false);
    browser.on_downloads = [downloads_rows, downloads_title] {
        const TabColours c = tabColours();
        downloads_box->setVisibility(browser.downloadsOpen());
        downloads_box->setBackgroundColor(c.line);
        downloads_panel->setBackgroundColor(c.shown);
        downloads_title->setColor(c.text);
        downloads_rows->clearChildren();
        const auto size = [](uint64_t b) {
            char out[32];
            if (b < 1024) std::snprintf(out, sizeof(out), "%llu B", static_cast<unsigned long long>(b));
            else if (b < 1024 * 1024) std::snprintf(out, sizeof(out), "%.0f KB", static_cast<double>(b) / 1024);
            else if (b < 1024ull * 1024 * 1024) std::snprintf(out, sizeof(out), "%.1f MB", static_cast<double>(b) / (1024 * 1024));
            else std::snprintf(out, sizeof(out), "%.2f GB", static_cast<double>(b) / (1024.0 * 1024 * 1024));
            return std::string(out);
        };
        const auto& list = browser.downloads();
        if (list.empty()) {
            auto none = std::make_shared<TextWidget>(fbx::xkit::tr("Nothing downloaded yet"), textSize(TextRole::Body));
            none->setColor(c.dim);
            downloads_rows->addChild(none);
        }
        constexpr size_t kShown = 6;
        for (size_t i = 0; i < list.size() && i < kShown; ++i) {
            const fbx::xkit::DownloadInfo& d = list[i];
            using St = fbx::shared::DownloadState;
            auto name = std::make_shared<TextWidget>(d.name, textSize(TextRole::Body));
            name->setColor(d.state == St::Failed || d.state == St::Cancelled ? c.dim : c.text);
            std::string said;
            switch (d.state) {
                case St::Active:
                    said = d.total ? fbx::xkit::trf("{0} of {1}", {size(d.received), size(d.total)}) + "  ·  " +
                                         std::to_string(std::min<uint64_t>(100, d.received * 100 / d.total)) + "%"
                                   : size(d.received);
                    break;
                case St::Done: said = size(d.received) + "  ·  " + fbx::xkit::tr("Done"); break;
                case St::Failed: said = fbx::xkit::tr("Failed"); break;
                case St::Cancelled: said = fbx::xkit::tr("Cancelled"); break;
            }
            auto status = std::make_shared<TextWidget>(said, textSize(TextRole::Body));
            status->setColor(c.dim);
            auto row = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{name, status});
            row->setGap(4);
            row->setPadding(8);
            row->setBorderRadius(radius::control);
            row->setBackgroundColor(c.strip);
            row->setFixedSize(kDownloadsWidth - 20, 0);   // every row the panel's width (not only one with a bar)
            constexpr float kInner = kDownloadsWidth - 20 - 16;
            if (d.state == St::Active) {
                auto bar = std::make_shared<FlexRow>();
                bar->setFixedSize(kInner, 4);
                bar->setBorderRadius(radius::pill(4.0f));
                bar->setBackgroundColor(c.line);
                if (d.total) {
                    auto done = std::make_shared<FlexRow>();
                    done->setFixedSize(std::max(2.0f, kInner * static_cast<float>(std::min(d.received, d.total)) / static_cast<float>(d.total)), 4);
                    done->setBorderRadius(radius::pill(4.0f));
                    done->setBackgroundColor(c.accent);
                    bar->addChild(done);
                }
                row->addChild(bar);
            }
            auto actions = std::make_shared<FlexRow>();
            actions->setGap(6);
            const uint32_t id = d.id;
            const auto act = [&actions](const char* label, float width, std::function<void()> f) {
                auto b = std::make_shared<ButtonWidget>(fbx::xkit::tr(label), std::move(f));
                b->setFixedSize(width, 26);
                b->setFontSize(textSize(TextRole::Body));
                actions->addChild(b);
            };
            if (d.state == St::Active) {
                act("Cancel", 64, [id] { cancelDownload(id); browser.refreshDownloads(); });
            } else if (d.state == St::Done) {
                act("Open", 56, [id] { openDownload(id, true); });
                act("Show in folder", 108, [id] { openDownload(id, false); });
            }
            if (actions->childCount() > 0) row->addChild(actions);
            downloads_rows->addChild(row);
        }
        XApplication::requestFrame();
    };
    // A text cut to fit a row (at a character, not inside one).
    const auto fit = [](const std::string& text, size_t most) {
        if (text.size() <= most) return text;
        size_t keep = most;
        while (keep > 0 && (static_cast<unsigned char>(text[keep]) & 0xC0) == 0x80) --keep;
        return text.substr(0, keep) + "…";
    };
    const auto bare = [](std::string url) {   // as Edge lists it: no https://
        if (url.starts_with("https://")) url.erase(0, 8);
        else if (url.starts_with("http://")) url.erase(0, 7);
        return url;
    };

    // Favourites and History, as in Edge: a list under the toolbar's Favourites (Ctrl+Shift+O)
    // or Ctrl+H; a row goes there, its ✕ takes it away.
    using Library = Browser::Library;
    static std::shared_ptr<FlexColumn> library_box;
    static std::shared_ptr<FlexColumn> library_panel;
    constexpr float kLibraryWidth = 400;
    auto library_rows = std::make_shared<FlexColumn>();
    library_rows->setGap(2);
    auto show_favourites = std::make_shared<ButtonWidget>(fbx::xkit::tr("Favourites"), [] { browser.showLibrary(Library::Favourites); });
    show_favourites->setFixedSize(96, 28);
    auto show_history = std::make_shared<ButtonWidget>(fbx::xkit::tr("History"), [] { browser.showLibrary(Library::History); });
    show_history->setFixedSize(80, 28);
    auto show_settings = std::make_shared<ButtonWidget>(fbx::xkit::tr("Settings"), [] { browser.showLibrary(Library::Settings); });
    show_settings->setFixedSize(84, 28);
    auto library_head = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{show_favourites, show_history, show_settings});
    library_head->setCrossAxisAlignment(CrossAxisAlignment::Center);
    library_head->setGap(6);
    library_head->addChild(std::make_shared<Spacer>(0, 1, true));
    {
        auto close = std::make_shared<ButtonWidget>("✕", [] { browser.showLibrary(Library::Closed); });
        close->setFixedSize(28, 28);
        library_head->addChild(close);
    }
    static auto history_search = std::make_shared<TextInputWidget>();
    history_search->setPlaceholder(fbx::xkit::tr("Search history"));
    history_search->setFontSize(textSize(TextRole::Body));
    history_search->setPadding(5);
    history_search->setFlexGrow(1.0f);
    history_search->setOnChanged([](const std::string& words) { browser.searchHistory(words); });
    auto clear_history = std::make_shared<ButtonWidget>(fbx::xkit::tr("Clear all"), [] { browser.forgetPage({}); });
    clear_history->setFixedSize(76, 28);
    clear_history->setFontSize(textSize(TextRole::Body));
    static auto history_tools = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{history_search, clear_history});
    history_tools->setGap(6);
    history_tools->setCrossAxisAlignment(CrossAxisAlignment::Center);
    history_tools->setFixedSize(kLibraryWidth - 20, 28);
    library_panel = std::make_shared<FlexColumn>();
    library_panel->setPadding(10);
    library_panel->setGap(10);
    library_panel->setBorderRadius(radius::card);
    library_panel->setFixedSize(kLibraryWidth, 0);
    library_box = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{library_panel});
    library_box->setPadding(1);
    library_box->setBorderRadius(radius::card + 1.0f);
    library_box->setStackAnchor(StackAnchor::TopRight);
    library_box->setMargin(8, 24, 0, 0);
    library_box->setVisibility(false);
    browser.on_library = [library_head, library_rows, show_favourites, show_history, show_settings, fit, bare] {
        const TabColours c = tabColours();
        const bool kept = browser.bookmarked(browser.currentUrl());
        const char* mark = kept ? "★" : "☆";
        if (star->getText() != mark) star->setText(mark);
        star->setAccessibilityLabel(fbx::xkit::tr(kept ? "Remove this page from favourites" : "Add this page to favourites"));
        star->setVisibility(Browser::keepable(browser.currentUrl()));
        const Library which = browser.library();
        library_box->setVisibility(which != Library::Closed);
        if (which == Library::Closed) return XApplication::requestFrame();
        library_box->setBackgroundColor(c.line);
        library_panel->setBackgroundColor(c.shown);
        show_favourites->setBackgroundColor(which == Library::Favourites ? c.accent : c.strip);
        show_history->setBackgroundColor(which == Library::History ? c.accent : c.strip);
        show_settings->setBackgroundColor(which == Library::Settings ? c.accent : c.strip);
        // (A hidden row would still take its room: the search is there for History only.)
        library_panel->clearChildren();
        library_panel->addChild(library_head);
        if (which == Library::History) library_panel->addChild(history_tools);
        library_panel->addChild(library_rows);
        history_search->setBackgroundColor(c.strip);
        library_rows->clearChildren();
        if (which == Library::Settings) {
            // As Edge's: the zoom for pages, where downloads go, clearing what's kept.
            const auto heading = [&](const char* text) {
                auto t = std::make_shared<TextWidget>(fbx::xkit::tr(text), textSize(TextRole::Subtitle));
                t->setColor(c.text);
                t->setFontWeight(600);
                t->setMargin(6, 0, 0, 0);
                library_rows->addChild(t);
            };
            const auto note = [&](const std::string& text) {
                auto t = std::make_shared<TextWidget>(text, textSize(TextRole::Body));
                t->setColor(c.dim);
                t->setWrap(true);   // (the longest was cut at the panel's edge)
                t->setFixedSize(kLibraryWidth - 20, 0);
                library_rows->addChild(t);
            };
            const auto small = [&](const std::string& text, float w, std::function<void()> act) {
                auto b = std::make_shared<ButtonWidget>(text, std::move(act));
                b->setFixedSize(w, 28);
                b->setFontSize(textSize(TextRole::Body));
                b->setBackgroundColor(c.strip);
                return b;
            };
            heading("Search engine");
            {
                auto row = std::make_shared<FlexRow>();
                row->setGap(6);
                for (const auto& [name, id] : Browser::engines()) {
                    auto b = small(name, name == "DuckDuckGo" ? 100 : 72, [id] { browser.setEngine(id); });
                    const bool on = browser.engineName() == name;
                    if (on) b->setBackgroundColor(c.accent);
                    b->setAccessibilityLabel(on ? fbx::xkit::trf("{0}: chosen", {name}) : name);
                    row->addChild(b);
                }
                library_rows->addChild(row);
            }
            note(fbx::xkit::tr("Words typed in the address field are searched for with it"));

            const auto pick = [&](const char* text, float w, bool on, std::function<void()> act) {
                const std::string name = fbx::xkit::tr(text);
                auto b = small(name, w, std::move(act));
                if (on) b->setBackgroundColor(c.accent);
                b->setAccessibilityLabel(on ? fbx::xkit::trf("{0}: chosen", {name}) : name);
                return b;
            };
            heading("Home page");
            {
                const std::string here = browser.currentUrl(), home = browser.homePage();
                auto row = std::make_shared<FlexRow>();
                row->setGap(6);
                row->addChild(pick("New tab page", 130, home.empty(), [] { browser.setHomePage({}); }));
                if (Browser::canBeHome(here))
                    row->addChild(pick("This page", 130, home == here, [here] { browser.setHomePage(here); }));
                library_rows->addChild(row);
                note(home.empty() ? fbx::xkit::tr("The Home button opens it. To pick a site, open it first")
                                  : fbx::xkit::trf("The Home button opens {0}", {fit(bare(home), 44)}));
            }

            heading("When the Browser starts");
            {
                auto row = std::make_shared<FlexRow>();
                row->setGap(6);
                row->addChild(pick("New tab", 130, !browser.startsHome(), [] { browser.setStartsHome(false); }));
                row->addChild(pick("The home page", 130, browser.startsHome(), [] { browser.setStartsHome(true); }));
                library_rows->addChild(row);
            }

            heading("Page zoom");
            auto less = small("−", 32, [] { browser.setDefaultZoom(-1); });
            less->setAccessibilityLabel(fbx::xkit::tr("Zoom pages out"));
            auto more = small("+", 32, [] { browser.setDefaultZoom(1); });
            more->setAccessibilityLabel(fbx::xkit::tr("Zoom pages in"));
            auto pct = std::make_shared<TextWidget>(std::to_string(std::lround(browser.defaultZoom() * 100)) + "%", 14.0f);
            pct->setColor(c.text);
            pct->setFixedSize(48, 0);
            auto zoom_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{less, pct, more});
            zoom_row->setGap(6);
            zoom_row->setCrossAxisAlignment(CrossAxisAlignment::Center);
            library_rows->addChild(zoom_row);
            note(fbx::xkit::tr("Sites you've zoomed (Ctrl+plus, Ctrl+minus) keep their own"));

            heading("Downloads");
            auto ask = small(std::string(browser.askWhere() ? "☑" : "☐") + "  " + fbx::xkit::tr("Ask where to save each file"), kLibraryWidth - 20,
                             [] { browser.setAskWhere(!browser.askWhere()); });
            ask->setAccessibilityLabel(fbx::xkit::tr(browser.askWhere() ? "Ask where to save each file: on" : "Ask where to save each file: off"));
            library_rows->addChild(ask);
            note(fbx::xkit::tr(browser.askWhere() ? "A PDF you open still goes to Downloads" : "Files go to your Downloads folder"));

            if (!browser.cameraSites().empty()) {
                heading("Camera");
                size_t left = 6;   // (the latest)
                for (const auto& [site, allowed] : browser.cameraSites()) {
                    if (left-- == 0) break;
                    auto name = std::make_shared<TextWidget>(fbx::xkit::trf(allowed ? "{0}: allowed" : "{0}: blocked", {site}), textSize(TextRole::Body));
                    name->setColor(c.text);
                    name->setWrap(true);   // (its end says whose it is)
                    name->setFixedSize(kLibraryWidth - 20 - 100, 0);
                    auto row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
                        name, small(fbx::xkit::tr("Ask again"), 92, [site = site] { XApplication::post([site] { browser.forgetCameraSite(site); }); })});
                    row->setGap(8);
                    row->setCrossAxisAlignment(CrossAxisAlignment::Center);
                    library_rows->addChild(row);
                }
            }

            heading("Clear browsing data");
            auto clear_row = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{
                small(fbx::xkit::tr("Clear history"), 120, [] { browser.clearHistory(); }),
                small(fbx::xkit::tr("Clear cookies"), 120, [] { browser.clearCookies(); })});
            clear_row->setGap(8);
            library_rows->addChild(clear_row);
            library_rows->addChild(small(fbx::xkit::tr("Clear saved files"), 160, [] { browser.clearKeptFiles(); }));
            note(fbx::xkit::tr("Parts of sites kept so they open faster: 500 MB at most"));
            if (!browser.cleared().empty()) note(browser.cleared());
            return XApplication::requestFrame();
        }
        const auto& list = which == Library::Favourites ? browser.bookmarkList() : browser.historyShown();
        if (list.empty()) {
            auto none = std::make_shared<TextWidget>(fbx::xkit::tr(which == Library::Favourites ? "No favourites yet: ☆ in the address field, or Ctrl+D"
                                                                                  : "Nothing in history"), textSize(TextRole::Body));
            none->setColor(c.dim);
            library_rows->addChild(none);
        }
        constexpr size_t kShown = 14;
        // Favourites: the newest at the top, as in Edge's list.
        for (size_t i = 0; i < list.size() && i < kShown; ++i) {
            const auto& p = which == Library::Favourites ? list[list.size() - 1 - i] : list[i];
            auto title = std::make_shared<TextWidget>(fit(p.title.empty() ? bare(p.url) : p.title, 46), 14.0f);
            title->setColor(c.text);
            auto where = std::make_shared<TextWidget>(fit(bare(p.url), 56), 12.0f);
            where->setColor(c.dim);
            const std::string url = p.url;
            auto remove = std::make_shared<ButtonWidget>("✕", [url, which] {
                if (which == Library::Favourites) browser.removeBookmark(url);
                else browser.forgetPage(url);
            });
            remove->setFixedSize(26, 26);
            remove->setFontSize(textSize(TextRole::Body));
            remove->setAccessibilityLabel(fbx::xkit::tr(which == Library::Favourites ? "Remove from favourites" : "Remove from history"));
            auto row = std::make_shared<ListTileWidget>();
            row->setTitle(title).setSubtitle(where).setTrailing(remove).setOnTap([url] {
                browser.showLibrary(Library::Closed);
                browser.go(url);
            });
            row->setFixedSize(kLibraryWidth - 20, 0);
            library_rows->addChild(row);
        }
        XApplication::requestFrame();
    };

    // Suggestions: under the address field as it's typed in; the arrows pick one.
    static std::shared_ptr<FlexColumn> suggest_box;
    static std::shared_ptr<FlexColumn> suggest_rows;
    suggest_rows = std::make_shared<FlexColumn>();
    suggest_rows->setPadding(4);
    suggest_rows->setGap(0);
    suggest_rows->setBorderRadius(radius::control);
    suggest_box = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{suggest_rows});
    suggest_box->setPadding(1);
    suggest_box->setBorderRadius(radius::control + 1.0f);
    suggest_box->setStackAnchor(StackAnchor::TopLeft);
    suggest_box->setVisibility(false);
    browser.on_suggestions = [fit, bare] {
        const TabColours c = tabColours();
        const auto& list = browser.suggestions();
        suggest_box->setVisibility(!list.empty());
        suggest_box->setBackgroundColor(c.line);
        suggest_rows->setBackgroundColor(c.shown);
        suggest_rows->clearChildren();
        // As wide as the address field: the window's, less the buttons either side of it.
        const float left = 6 + 4 * (kNavButtonWidth + 6), right = 6 + 2 * (kNavButtonWidth + 6);
        int window_w = 0, window_h = 0;
        XApplication::windowSize(window_w, window_h);
        const float width = std::max(240.0f, static_cast<float>(window_w) - left - right);
        suggest_box->setMargin(-2, 0, 0, left);
        for (size_t i = 0; i < list.size(); ++i) {
            const auto& p = list[i];
            auto mark = std::make_shared<TextWidget>(p.bookmark ? "★" : "↺", textSize(TextRole::Body));
            mark->setColor(c.dim);
            mark->setFixedSize(18, 0);
            auto where = std::make_shared<TextWidget>(fit(bare(p.url), 70), textSize(TextRole::Body));
            where->setColor(c.text);
            auto title = std::make_shared<TextWidget>(p.title.empty() ? std::string{} : "  –  " + fit(p.title, 60), textSize(TextRole::Body));
            title->setColor(c.dim);
            auto line = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{mark, where, title});
            line->setCrossAxisAlignment(CrossAxisAlignment::Center);
            const std::string url = p.url;
            auto row = std::make_shared<ListTileWidget>();
            row->setTitle(line).setOnTap([url] { browser.go(url); });
            row->setFixedSize(width - 10, 40);
            row->setBorderRadius(radius::control);
            if (static_cast<int>(i) == browser.suggestion()) row->setBackgroundColor(Color{c.accent.r, c.accent.g, c.accent.b, 0.35f});
            suggest_rows->addChild(row);
        }
        XApplication::requestFrame();
    };

    // A page wants the camera: which site, and the user's answer, kept for it.
    static std::shared_ptr<FlexRow> camera_box;   // (its frame: a line round it)
    static std::shared_ptr<FlexRow> lost_box;     // the question about lost tabs, below
    static bool lost_asked = false, camera_asked = false;
    // One question at a time: side by side they'd be over each other in a narrow window.
    static const auto show_questions = [] {
        camera_box->setVisibility(camera_asked);
        lost_box->setVisibility(lost_asked && !camera_asked);
        XApplication::requestFrame();
    };
    static std::shared_ptr<TextWidget> camera_text;
    static std::shared_ptr<FlexColumn> camera_card;
    camera_text = std::make_shared<TextWidget>("", textSize(TextRole::Body));
    camera_text->setWrap(true);   // (a long address is all there: its end says whose it is)
    camera_text->setFixedSize(320, 0);
    auto camera_block = std::make_shared<ButtonWidget>(fbx::xkit::tr("Block"), [] { browser.answerCamera(false); });
    auto camera_allow = std::make_shared<ButtonWidget>(fbx::xkit::tr("Allow"), [] { browser.answerCamera(true); });
    for (const auto& b : {camera_block, camera_allow}) b->setFixedSize(90, 30);
    auto camera_buttons = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{camera_block, camera_allow});
    camera_buttons->setGap(8);
    camera_card = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{camera_text, camera_buttons});
    camera_card->setPadding(14);
    camera_card->setGap(12);
    camera_card->setBorderRadius(radius::card);
    camera_box = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{camera_card});
    camera_box->setPadding(1);
    camera_box->setBorderRadius(radius::card + 1.0f);
    camera_box->setStackAnchor(StackAnchor::TopLeft);
    camera_box->setMargin(8, 0, 0, 24);
    camera_box->setVisibility(false);
    browser.on_camera_question = [](const std::string& site) {
        if (!site.empty()) camera_text->setText(std::string(ICON_CAMERA) + "  " + fbx::xkit::trf("{0} wants to use your camera", {site}));
        camera_asked = !site.empty();
        show_questions();
    };

    // After a sudden end: whether to open the tabs it had.
    static std::shared_ptr<TextWidget> lost_text;
    static std::shared_ptr<FlexColumn> lost_card;
    lost_text = std::make_shared<TextWidget>("", textSize(TextRole::Body));
    lost_text->setWrap(true);
    lost_text->setFixedSize(320, 0);
    auto lost_open = std::make_shared<ButtonWidget>(fbx::xkit::tr("Restore"), [] { browser.answerLostTabs(true); });
    auto lost_leave = std::make_shared<ButtonWidget>(fbx::xkit::tr("No, thanks"), [] { browser.answerLostTabs(false); });
    for (const auto& b : {lost_open, lost_leave}) b->setFixedSize(110, 30);
    auto lost_buttons = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{lost_open, lost_leave});
    lost_buttons->setGap(8);
    lost_card = std::make_shared<FlexColumn>(std::vector<std::shared_ptr<Widget>>{lost_text, lost_buttons});
    lost_card->setPadding(14);
    lost_card->setGap(12);
    lost_card->setBorderRadius(radius::card);
    lost_box = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{lost_card});
    lost_box->setPadding(1);
    lost_box->setBorderRadius(radius::card + 1.0f);
    lost_box->setStackAnchor(StackAnchor::TopRight);
    lost_box->setMargin(8, 24, 0, 0);
    lost_box->setVisibility(false);
    browser.on_lost_tabs = [](size_t tabs) {
        if (tabs == 1) lost_text->setText(fbx::xkit::tr("The Browser ended suddenly. Open the page you had open?"));
        else if (tabs) lost_text->setText(fbx::xkit::trf("The Browser ended suddenly. Open the {0} tabs you had open?", {std::to_string(tabs)}));
        lost_asked = tabs != 0;
        show_questions();
    };

    // Said when a page takes the whole screen: whose it is, and how to leave.
    static std::shared_ptr<TextWidget> full_text;
    static std::shared_ptr<FlexRow> full_box;
    static std::chrono::steady_clock::time_point full_until;
    full_text = std::make_shared<TextWidget>("", textSize(TextRole::Body));
    full_box = std::make_shared<FlexRow>(std::vector<std::shared_ptr<Widget>>{full_text});
    full_box->setPadding(14);
    full_box->setBorderRadius(radius::card);
    full_box->setStackAnchor(StackAnchor::TopCenter);
    full_box->setMargin(24, 0, 0, 0);
    full_box->setVisibility(false);

    auto page_area = std::make_shared<StackWidget>(std::vector<std::shared_ptr<Widget>>{scroll, lost_box, find_box, downloads_box, library_box, suggest_box, camera_box, full_box});

    auto root = std::make_shared<FlexColumn>();
    root->addChild(tab_row);
    root->addChild(toolbar);
    root->addChild(std::make_shared<FlexibleWidget>(page_area));

    XApplication::setOnFrame([toolbar, address, go_back, go_forward, find_field, find_row, find_count] {
        watchedStill();
        // (Greyed with nowhere to go, as in the right-click menu.)
        go_back->setDisabled(!browser.canGoBack());
        go_forward->setDisabled(!browser.canGoForward());
        // (The theme comes after the window does, and may change: the toolbar's the shown tab's,
        // the address field the strip's, so it shows on the toolbar as in Windows 11.)
        const TabColours c = tabColours();
        toolbar->setBackgroundColor(c.shown);
        address->setBackgroundColor(c.strip);
        find_box->setBackgroundColor(c.line);
        find_row->setBackgroundColor(c.shown);
        camera_box->setBackgroundColor(c.line);
        camera_card->setBackgroundColor(c.shown);
        camera_text->setColor(c.text);
        lost_box->setBackgroundColor(c.line);
        lost_card->setBackgroundColor(c.shown);
        lost_text->setColor(c.text);
        if (browser.cameraOn() != camera_badge->isVisible()) camera_badge->setVisibility(browser.cameraOn());
        full_box->setBackgroundColor(c.strip);
        full_text->setColor(c.text);
        if (full_box->isVisible() && std::chrono::steady_clock::now() >= full_until) full_box->setVisibility(false);
        find_field->setBackgroundColor(c.strip);
        const bool zoomed = Browser::zoom() != browser.defaultZoom();   // (as Edge: off the default)
        if (zoomed) {
            std::string said = std::to_string(std::lround(Browser::zoom() * 100)) + "%";
            if (said != zoom_badge->getText()) zoom_badge->setText(std::move(said));
        }
        if (zoomed != zoom_badge->isVisible()) zoom_badge->setVisibility(zoomed);
        if (find_box->isVisible()) {
            const auto [current, count] = browser.findCount();
            std::string said = find_field->text().empty() ? std::string{}
                             : std::to_string(current) + "/" + std::to_string(count);
            if (said != find_count->text()) find_count->setText(std::move(said));
            find_count->setColor(count == 0 && !find_field->text().empty() ? c.dim : c.text);
        }
        static bool hooked = false;
        if (!hooked && XApplication::getBus()) {
            hooked = true;
            XApplication::getBus()->OnBroadcast([](const fbx::shared::XBusMessage& m) {
                if (fbx::xkit::webdata::isChange(m.service_name_, m.opcode_)) browser.webDataChanged();
            });
            browser.loadBookmarks();
        }
        if (!browser.suggestions().empty()) {
            const auto focused = XApplication::getFocusedElement();
            if (!focused || focused->sourceWidget() != address) browser.hideSuggestions();
        }
        browser.onFrame();
    });
    XApplication::setDrawNeeded([] { return browser.drawNeeded(); });
    XApplication::setOnBreathe([] { return browser.videosMeanwhile(); });
    XApplication::setWheelWaits([](const fbx::shared::InputMessage& turn) {
        const auto page = g_page_element.lock();
        return page && page->wheelWaits(turn.modifiers_);
    });
    XApplication::setOnShown([](bool shown) { browser.setShown(shown); });
    XApplication::setOnTabClose([](bool window) { browser.closeAsked(window); });
    XApplication::setOnResize([](int w, int h) { browser.windowResized(w, h); });
    static std::chrono::steady_clock::time_point pointer_let_go{};
    XApplication::setOnPointerHeld([](bool on) {
        const bool by_page = browser.let_go_;
        browser.pointerHeld(on, by_page);
        if (!on && !by_page) pointer_let_go = std::chrono::steady_clock::now();
        if (on) {
            const std::string site = browser.siteShown();
            full_text->setText((site.empty() ? "" : site + " \u00b7 ") + fbx::xkit::tr("Esc shows the pointer again"));
            full_until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            XApplication::wakeIn(4050);
        }
        full_box->setVisibility(on);
    }, [](float dx, float dy) { browser.pointerMoved(dx, dy); });
    XApplication::setOnFullscreen([tab_row, toolbar, close_find](bool on) {
        if (on && find_box->isVisible()) close_find();
        tab_row->setVisibility(!on);
        toolbar->setVisibility(!on);
        const std::string site = browser.siteShown();
        full_text->setText((site.empty() ? "" : site + " \u00b7 ") + fbx::xkit::tr("Esc leaves full screen"));
        full_box->setVisibility(on);
        full_until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        if (on) XApplication::wakeIn(4050);
        browser.fullScreenChanged(on);
    });
    const auto shortcut = [address, find_field, open_find, close_find](const fbx::shared::InputMessage& key) {
        constexpr int kF5 = 63, kL = 38, kR = 19, kLeft = 105, kRight = 106;
        constexpr int kF = 33, kF3 = 61, kEnter = 28, kEsc = 1;
        constexpr uint32_t kCtrl = 2, kAlt = 4;
        // The whole screen a page has: Esc gives it back, whatever the page makes of its keys.
        if (key.value_a_ == kEsc && XApplication::isFullscreen()) {
            XApplication::setFullscreen(false);
            return true;
        }
        // (The Esc the pointer was let go by: the desktop's, not the page's.)
        if (key.value_a_ == kEsc && std::chrono::steady_clock::now() - pointer_let_go < std::chrono::milliseconds(500)) {
            pointer_let_go = {};
            return true;
        }
        // Find on the page: Ctrl+F opens it (or goes back to it); in it, Enter is the next
        // match and Shift+Enter the one before, as F3 and Shift+F3 are anywhere; Esc closes it.
        if (key.value_a_ == kF && (key.modifiers_ & kCtrl) && !(key.modifiers_ & 1)) {
            open_find();
            return true;
        }
        if (fbx::xkit::Print::isShortcut(static_cast<int>(key.type_), key.value_a_, key.value_b_, static_cast<int>(key.modifiers_))) {
            browser.print();
            return true;
        }
        const auto focused = XApplication::getFocusedElement();
        const bool in_find = focused && focused->sourceWidget() == find_field;
        if (find_box->isVisible() && (key.value_a_ == kF3 || (in_find && key.value_a_ == kEnter))) {
            browser.findStep((key.modifiers_ & 1) ? -1 : 1);
            return true;
        }
        if (in_find && key.value_a_ == kEsc) {
            close_find();
            return true;
        }
        // Text selected on the page: Ctrl+C copies it, Ctrl+A selects all of it. (Not when
        // the keys are a field's: the address, find, or one on the page.)
        constexpr int kC = 46, kA = 30;
        if ((key.modifiers_ & kCtrl) && !(key.modifiers_ & (kAlt | 1)) && (key.value_a_ == kC || key.value_a_ == kA)) {
            const bool in_bar = focused && (focused->sourceWidget() == address || focused->sourceWidget() == find_field);
            const Page* shown = browser.node().keysPage();   // (the page, or the frame in it that has the keys)
            if (!in_bar && !(shown && web::isTypedInto(web::controlKind(shown->forms.focused)))) {
                if (key.value_a_ == kA) {
                    browser.node().selectAllText();
                    return true;
                }
                if (browser.node().hasSelection()) {
                    (void)browser.copyFrom(browser.node().keysPage(), browser.node().selectedIn(), false, browser.node().selectedText(), browser.node().selectedHtml());
                    return true;
                }
            }
        }
        // Favourites and History: Ctrl+D keeps this page (or not), Ctrl+Shift+O and Ctrl+H
        // open their lists; Esc closes one, and the suggestions.
        constexpr int kD = 32, kH = 35, kO = 24, kUp = 103, kDown = 108;
        const bool in_address = focused && focused->sourceWidget() == address;
        if (in_address && !browser.suggestions().empty()) {
            if (key.value_a_ == kDown || key.value_a_ == kUp) {
                browser.pickSuggestion(key.value_a_ == kDown ? 1 : -1);
                return true;
            }
            if (key.value_a_ == kEsc) {
                browser.hideSuggestions();
                return true;
            }
        }
        if (in_address && key.value_a_ == kEsc && browser.library() == Browser::Library::Closed && !browser.downloadsOpen()) {
            // (An open list closes first.)
            browser.revertAddress();
            return true;
        }
        if ((key.modifiers_ & kCtrl) && !(key.modifiers_ & kAlt)) {
            if (key.value_a_ == kD && !(key.modifiers_ & 1)) {
                browser.toggleBookmark();
                return true;
            }
            const auto toggle = [](Browser::Library which) {
                browser.showLibrary(browser.library() == which ? Browser::Library::Closed : which);
            };
            if (key.value_a_ == kH && !(key.modifiers_ & 1)) { toggle(Browser::Library::History); return true; }
            if (key.value_a_ == kO && (key.modifiers_ & 1)) { toggle(Browser::Library::Favourites); return true; }
        }
        if (key.value_a_ == kEsc && browser.library() != Browser::Library::Closed) {
            browser.showLibrary(Browser::Library::Closed);
            return true;
        }
        // Downloads: Ctrl+J opens or closes the list, Esc closes it.
        constexpr int kJ = 36;
        if (key.value_a_ == kJ && (key.modifiers_ & kCtrl) && !(key.modifiers_ & 1)) {
            browser.showDownloads(!browser.downloadsOpen());
            return true;
        }
        if (key.value_a_ == kEsc && browser.downloadsOpen()) {
            browser.showDownloads(false);
            return true;
        }
        // Zoom: Ctrl+plus (or =), Ctrl+minus, Ctrl+0, on the keypad too.
        constexpr int kMinus = 12, kEqual = 13, k0 = 11, kPadMinus = 74, kPadPlus = 78, kPad0 = 82;
        if (key.modifiers_ & kCtrl) {
            if (key.value_a_ == kEqual || key.value_a_ == kPadPlus) { browser.zoomStep(1); return true; }
            if (key.value_a_ == kMinus || key.value_a_ == kPadMinus) { browser.zoomStep(-1); return true; }
            if (key.value_a_ == k0 || key.value_a_ == kPad0) { browser.zoomReset(); return true; }
        }
        if (key.value_a_ == kF5 || (key.value_a_ == kR && (key.modifiers_ & kCtrl))) {
            browser.reload();
            return true;
        }
        constexpr int kF11 = 87;   // the page alone on the whole screen, and back (Esc too)
        if (key.value_a_ == kF11 && !(key.modifiers_ & (kCtrl | kAlt))) {
            XApplication::setFullscreen(!XApplication::isFullscreen());
            return true;
        }
        constexpr int kHomeKey = 102;
        if (key.value_a_ == kHomeKey && (key.modifiers_ & kAlt) && !(key.modifiers_ & kCtrl)) {
            browser.home();
            return true;
        }
        // The address field: Ctrl+L, Alt+D or F6, as in Edge.
        constexpr int kAddressD = 32, kF6 = 64;
        if ((key.value_a_ == kL && (key.modifiers_ & kCtrl) && !(key.modifiers_ & 1)) || (key.value_a_ == kAddressD && (key.modifiers_ & kAlt) && !(key.modifiers_ & kCtrl)) ||
            (key.value_a_ == kF6 && !(key.modifiers_ & (kCtrl | kAlt)))) {
            if (!XApplication::focusWidget(address)) return false;
            address->selectAll();
            return true;
        }
        // Tabs: Ctrl+T and Ctrl+Shift+T. (Ctrl+W, Ctrl+Tab and Ctrl+1..9 are the desktop's:
        // they work whatever the page is doing.)
        constexpr int kT = 20;
        constexpr uint32_t kShift = 1;
        if (key.modifiers_ & kCtrl) {
            if (key.value_a_ == kT && (key.modifiers_ & kShift)) { browser.reopenClosedTab(); return true; }
            if (key.value_a_ == kT) { browser.newTab(); return true; }
            constexpr int kU = 22;
            if (key.value_a_ == kU && !(key.modifiers_ & (kShift | kAlt))) {
                const Page* in = !focused || focused == g_page_element.lock() ? browser.node().keysPage() : nullptr;
                const web::Node* at = in ? in->forms.focused : nullptr;
                if (at && web::controlKind(at) == web::ControlKind::None && web::editingHost(at) == at) return false;   // (underlined)
                browser.viewSource();
                return true;
            }
        }
        if (key.modifiers_ & kAlt) {
            if (key.value_a_ == kLeft) { browser.back(); return true; }
            if (key.value_a_ == kRight) { browser.forward(); return true; }
        }
        // Nothing has the keyboard: the page does. (A field takes letters when nobody else is
        // asked: they went into the address, and a game's W, A, S and D with them.)
        if (!focused)
            if (const auto page = g_page_element.lock()) XApplication::requestFocus(page);
        return false;
    };
    // The page first, as in other browsers, while it has the keyboard: what it keeps isn't the
    // Browser's. But not a new tab, nor (the desktop's) the others of tabs; and Esc is the
    // Browser's while there's something of its own to close, and the page's after that.
    XApplication::setOnShortcut([shortcut](const fbx::shared::InputMessage& key) {
        constexpr int kT = 20, kF3 = 61, kF5 = 63, kF6 = 64, kF11 = 87;
        const auto page = g_page_element.lock();
        if (page) page->keyUsed();
        const auto focused = XApplication::getFocusedElement();
        const bool combined = (key.modifiers_ & (2u | 4u)) != 0;
        const bool offered = page && (!focused || focused == page) && browser.library() == Browser::Library::Closed && !browser.downloadsOpen() &&
                             !((key.modifiers_ & 2u) && key.value_a_ == kT) &&
                             (combined || key.value_a_ == kF3 || key.value_a_ == kF5 || key.value_a_ == kF6 || key.value_a_ == kF11);
        if (offered && page->offerKey(key)) return true;
        if (!shortcut(key)) return false;
        if (page) page->keyUsed();
        return true;
    });

    // A page's pictures, scripts and requests go and come apart from its window's traffic,
    // not waiting on the UI thread while its scripts run.
    fbx::xkit::useFetchChannel();
    // The graphics driver for WebGL, opened meanwhile (it reads files: before the sandbox).
    web::PageScript::setGpuImages([](uint32_t w, uint32_t h) -> std::shared_ptr<web::GpuImage> {
        auto image = std::make_shared<CanvasOnGpu>();
        image->shared = fbx::xkit::makeSharedImage(w, h);
        if (!image->shared) return nullptr;
        image->fd = std::exchange(image->shared->fd, -1);
        image->bytes = image->shared->bytes;
        std::memcpy(image->device, image->shared->device, sizeof image->device);
        std::memcpy(image->driver, image->shared->driver, sizeof image->driver);
        return image;
    });
    std::thread webgl_driver = threadOrHere([] { (void)web::prepareWebGL(); });
    // And the fonts, each found among all there are and opened: while the window's asked
    // for, not after; on threads of their own, a family and style each.
    std::thread fonts = threadOrHere([] {
        using fbx::xrender::FontManager;
        using fbx::xrender::FontStyle;
        using fbx::xrender::FontWeight;
        std::vector<std::thread> each;
        for (const char* family : {"", "sans-serif", "serif", "monospace"})
            for (const FontStyle style : {FontStyle::Normal, FontStyle::Italic})
                each.push_back(threadOrHere([family, style] {
                    for (const int weight : {100, 200, 300, 400, 500, 600, 700, 800, 900})
                        (void)FontManager::getFace(family, static_cast<FontWeight>(weight), style);
                }));
        each.push_back(threadOrHere([] {
            (void)FontManager::getCjkFace();
            (void)FontManager::getHangulFace();
            (void)FontManager::getHangulFace(true);
            (void)FontManager::getCjkFace(true);
            (void)FontManager::getLastResortFace();
        }));
        for (std::thread& t : each)
            if (t.joinable()) t.join();
    });
    const int status = XApplication::Run(root, "/tmp/freebsdx.sock", false, false, [start, toolbar, &webgl_driver, &fonts](XBusClient& xbus) {
        g_xbus = &xbus;
        constexpr float kToDragBy = 72.0f;   // (Windows 11's leaves about this much)
        tabs->reserve = kToDragBy + XApplication::titleButtonsWidth();
        refresh_tabs();
        if (webgl_driver.joinable()) webgl_driver.join();
        // The last chance to open font files: the sandbox closes right after this.
        if (fonts.joinable()) fonts.join();
        browser.loadZooms();
        browser.loadHome();
        if (start.starts_with("xweb-handoff:")) XApplication::post([token = start.substr(13)] { browser.takeOver(token); });
        else XApplication::post([start] {
            // (Asked first: this tab's own state, once shown, is the session's too.)
            browser.begin(start.empty());
            if (!start.empty()) browser.go(start);
        });
    });
    // Loads may still be running on other threads, using what would be destroyed here.
    std::_Exit(status);
}
