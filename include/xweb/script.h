#pragma once

// A page's scripts: its <script>s run on our engine, with window, document, elements,
// events and timers bound to the page's own tree. One per page, on one thread.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "xweb/dom.h"
#include "xweb/forms.h"
#include "xweb/media_source.h"
#include "xweb/paint.h"

namespace fbx::xweb {

struct ElementRect {
    float x = 0, y = 0, w = 0, h = 0;   // page coordinates
    float lx = 0, ly = 0, lw = -1, lh = -1;   // laid out, the transforms it's in aside (lw < 0: the same)
};

// A message's data between two scripts' engines (a page and its frame, or its worker): copied
// out of the one, made again in the other. Opaque outside the script code.
struct CrossMessage;

// Opens the graphics driver WebGL contexts are made with (false if there's none): before
// a sandbox closes, as it needs files. Done when the first context is wanted otherwise.
bool prepareWebGL();

// An image on the painter's GPU, for a canvas's WebGL to draw in (RGBA, optimal tiling,
// its own allocation).
struct GpuImage {
    virtual ~GpuImage() = default;
    int fd = -1;                          // its memory: taken (and -1) once imported
    uint64_t bytes = 0;
    uint8_t device[16]{}, driver[16]{};   // the GPU's and its driver's UUIDs
};

class PageScript {
public:
    // What the page's scripts can ask of the browser around them.
    struct Host {
        std::string url;
        std::string base;
        float viewport_w = 1000, viewport_h = 800;
        FormState* forms = nullptr;
        std::function<void(std::string_view level, const std::string& text)> console;
        std::function<void(const std::string& url)> navigate;
        // history.pushState (push) or replaceState with an address: the page's own address
        // changed without loading (a single-page site's: YouTube's next video). The browser's
        // address field, its title and Back follow it. `entry`: which of this page's own
        // places in the history it is now (0: as it was loaded), for traversed().
        std::function<void(const std::string& url, bool push, size_t entry)> address_changed;
        // location.replace(url) (`asked`), or gone to while still loading: the place of this
        // page is the next one's, or Back would only bounce. Unset: navigate.
        std::function<void(const std::string& url, bool asked)> navigate_instead;
        // history.go(n), back() and forward(); 0: loaded again. Unset: only within the page.
        std::function<void(int by)> travel;
        size_t history_before = 0;   // places in the history before this page's
        size_t history_length = 1;
        // Scrolled to what this fragment names (location.hash = "#there").
        std::function<void(const std::string& fragment)> to_fragment;
        // window.open(url): a new tab with it, if the browser lets this one (just after a
        // click, as a browser blocks windows not asked for). Unset: none.
        std::function<void(const std::string& url)> open_window;
        std::function<std::optional<ElementRect>(const Node*)> rect;
        // The same from the layout there is, not laid out again for what's changed since
        // (IntersectionObserver's checks, as a browser's come after a frame's layout).
        // Unset: as `rect`.
        std::function<std::optional<ElementRect>(const Node*)> rect_as_laid_out;
        // By that layout too: what's left to see of anything there is in the boxes that cut
        // off what they've no room for, from the element out to `root` (that one too; null:
        // all but the window). None: nothing cuts it. Unset: never asked.
        std::function<std::optional<ElementRect>(const Node*, const Node* root)> clip_as_laid_out;
        // A text node's boxes, a line's worth each, on the page (for a Range over it).
        std::function<std::vector<ElementRect>(const Node* text)> text_rects;
        // What's selected of the page's text: from where to where (text nodes, and bytes in
        // them; the focus is the end that moves), and as it's copied. And to select it
        // (null: nothing). Without these, only a script's own selection is known.
        struct PageSelection {
            const Node* anchor = nullptr;
            size_t anchor_at = 0;
            const Node* focus = nullptr;
            size_t focus_at = 0;
            std::string text;
        };
        // (Or in a blank frame, whose document the page's scripts made: `root` is the document's
        // it's to be in, or that nothing of is to be selected.)
        std::function<std::optional<PageSelection>()> page_selection;
        std::function<void(const Node* root, const PageSelection*)> select_page;
        // These have been out of the page a while and nothing can come to them again: what's kept
        // by any of them can go. (As they were, then emptied. Told while scripts' memory is being
        // collected: no script may run, nor anything be asked of the page's.)
        std::function<void(const std::vector<const Node*>&)> let_go;
        // A page's own "Copy" button: to the clipboard, with how it looks (html, or empty). False: not
        // now (it's only for a page that was just clicked or typed in).
        std::function<bool(const std::string& text, const std::string& html)> copy_text;
        // The element shown at a point of the page (not the window); null if none.
        std::function<Node*(float page_x, float page_y)> element_at;
        // For 2D canvases. Text in a CSS font at `scale` times its size: its coverage (in
        // the alpha of `mask`, left edge at the pen, top `ascent` above the baseline) when
        // `render`, and its metrics either way, in unscaled px. Null: no fonts here.
        struct CanvasText {
            Raster mask;
            float advance = 0, ascent = 0, descent = 0;
        };
        std::function<std::optional<CanvasText>(const std::string& text, const std::string& font, float scale, bool render)> canvas_text;
        // Load this image (an <img> a script set a src on): imageLoaded() says when, even
        // when it was here already.
        // `cors`: with a crossorigin attribute (so a canvas it's drawn on can be read, if
        // its server lets the page).
        std::function<void(const std::string& url, bool cors)> load_image;
        // Whether this image (its absolute URL) is on its way: the window's "load" waits for
        // it. Without this, it waits for none.
        std::function<bool(const std::string& url)> image_pending;
        // Whether one of the page's scripts (its absolute URL) is on its way: waited for, in
        // its turn, by fetch_script.
        std::function<bool(const std::string& url)> script_coming;
        // A loaded image's pixels, by its URL (null if it isn't loaded): `tainted` if it's
        // another site's, which didn't let the page read it.
        std::function<std::shared_ptr<const Raster>(const std::string& url)> image_pixels;
        // Image bytes (a PNG, JPEG, ... of this MIME type) decoded: null if they aren't one.
        std::function<std::shared_ptr<const Raster>(const std::string& bytes, const std::string& type)> decode_image;
        // An image's state by its absolute URL: still coming, or here (with its size), or failed.
        struct ImageState {
            bool done = false, ok = false;
            uint32_t width = 0, height = 0;
        };
        std::function<ImageState(const std::string& url)> image_state;
        // A stylesheet by its absolute URL: nullopt while it isn't here (its "load" comes
        // with sheetLoaded), else whether it loaded. One a script links again, already
        // fetched, has its "load" all the same.
        std::function<std::optional<bool>(const std::string& url)> sheet_state;
        // A fetched stylesheet's text by its absolute URL (a <link>'s sheet's cssRules).
        std::function<std::optional<std::string>(const std::string& url)> sheet_text;
        // Shared: the same element's asked about again and again (a script's
        // getComputedStyle in a loop), so the host keeps it until styles change.
        std::function<std::shared_ptr<const std::unordered_map<std::string, std::string>>(const Node*)> computed_style;
        // One property of it (none: not one the host gives), for a page that reads one
        // or two: making all of them each time was most of what getComputedStyle cost.
        std::function<std::optional<std::string>(const Node*, const std::string& name)> computed_value;
        std::function<void(const Node*)> activate;     // a click's default action (a link, a checkbox, a submit button)
        std::function<void(const Node* form, const Node* by)> submit;   // form.submit(): no event, straight off; or requestSubmit(), by a button
        std::function<void(const Node*)> focus;
        std::function<void(const Node*)> blur;
        // A form wasn't sent, for what's in this field (or isn't): the person is told, and led to it.
        std::function<void(const Node*, const std::string& why)> refused;
        std::function<void(float x, float y)> scroll_to;
        std::function<float()> scroll_y;
        std::function<float()> scroll_x;   // (none: it isn't scrolled across)
        std::function<float()> reach;      // how wide what's on the page is, its width or more (none: its width)
        // A box that scrolls by itself (overflow: auto): how far it is, and how large what's in
        // it is. None if it's not one.
        struct ScrolledBox { float left = 0, top = 0, content_w = 0, content_h = 0; };
        std::function<std::optional<ScrolledBox>(const Node*)> scrolled_box;
        // To there, at once or `smooth`: sliding. (One that hides what it's no room for too.)
        std::function<void(const Node*, float left, float top, bool smooth)> scroll_box;
        // A script the page wants that wasn't fetched ahead (import(), a module's
        // import): fetched now, its text (or nothing) handed back later on this thread.
        // `charset`: what to read it as if the response doesn't say (a script's charset
        // attribute; "utf-8" for modules; empty: as the page is).
        std::function<void()> breathe;   // called now and then as scripts run (js::Runtime::on_breathe)
        std::function<void()> collecting;   // and in a collection of their memory (js::Runtime::on_collecting)
        // Called from any thread when there's something for tick() to do (a worker's
        // message): brings the page's loop round.
        std::function<void()> wake;
        bool worker = false;   // a worker's script (script_worker.cc makes those)
        // A frame's: its window.parent and top are its page's (posted to, not reached into).
        bool framed = false;
        std::string window_name;   // window.name to begin with (a frame's: its <iframe name>)
        std::string referrer;      // document.referrer: the page this one was loaded from
        std::vector<std::string> ancestor_origins;   // a frame's: the origins of the pages it's in, nearest first
        // postMessage to a frame of this page (the <iframe>), or from a frame to its page:
        // the browser hands it to that one's receiveMessage if target_origin allows.
        std::function<void(const Node* iframe, std::shared_ptr<const struct CrossMessage> message, const std::string& target_origin)> post_to_frame;
        std::function<void(std::shared_ptr<const struct CrossMessage> message, const std::string& target_origin)> post_to_parent;
        std::function<void(std::shared_ptr<const struct CrossMessage> message, const std::string& target_origin)> post_to_top;   // (a frame in a frame's)
        // A frame's: the names of its page's other frames (parent.frames[name]), and a
        // message to the one by that name (its receiveSiblingMessage).
        std::function<std::vector<std::string>()> sibling_names;
        std::function<void(const std::string& name, std::shared_ptr<const struct CrossMessage> message, const std::string& target_origin)> post_to_sibling;
        std::function<void(const std::string& url, const std::string& charset, bool module, std::function<void(std::optional<std::string>)> done)> fetch_script;
        // fetch() and XMLHttpRequest: the request, and later on this thread its response.
        // The browser decides what a page may reach (see the viewer's policy).
        struct Request {
            std::string url;            // absolute
            std::string method = "GET";
            std::string content_type;
            std::string body;
            std::vector<std::pair<std::string, std::string>> headers;   // what the page may send, and Origin/Referer
            bool cookies = false;       // send and keep cookies (decided by the fetch algorithm)
        };
        struct Response {
            bool ok = false;            // a response came back (any status)
            int status = 0;
            std::string url;            // after redirects
            std::string content_type;
            std::string body;
            std::vector<std::pair<std::string, std::string>> headers;   // lower-case names; never Set-Cookie
            std::string error;          // when not ok: why
        };
        std::function<void(const Request&, std::function<void(Response)> done)> fetch;
        // The same, the answer's body as it arrives (a video's bytes as they come, a chat's
        // words as they're written): `head` once, with all but the body, or, not ok, why it
        // failed (nothing follows); then `piece` for each part of the body, in order, the
        // last with `end` (and `error`, if it stopped short). `piece` says whether more's
        // wanted: not once the page has aborted it or cancelled its stream, and then the
        // browser is to stop the transfer. Nothing: bodies come whole.
        std::function<void(const Request&, std::function<void(Response)> head,
                           std::function<bool(std::string piece, bool end, std::string error)> piece)> fetch_pieces;
        // The same, waited for (a synchronous XMLHttpRequest: open(method, url, false)).
        // Nothing: not here, and such a request is sent the usual way instead.
        std::function<std::optional<Response>(const Request&)> fetch_sync;
        // document.cookie through the browser's own cookies (the server's, and what scripts
        // set, sent with requests): with `set` null, what a script at `url` may read; else
        // sets one. Nothing: not available, and the page's scripts keep theirs to themselves.
        std::function<std::optional<std::string>(const std::string& url, const std::string* set)> cookie;
        // localStorage kept between runs by the browser: all that the address of a page at `url`
        // has (nothing: it can't be kept, and lasts as long as this process), and what its
        // scripts changed since (false: it couldn't be).
        struct StorageChange {
            enum Kind { Set, Remove, Clear } kind = Set;
            std::u16string key, value;
        };
        std::function<std::optional<std::vector<std::pair<std::u16string, std::u16string>>>(const std::string& url)> storage_read;
        std::function<bool(const std::string& url, const std::vector<StorageChange>&)> storage_write;
        // IndexedDB kept by the browser: a request to the ordered store of a page's address at
        // `url`, and its answer, on this thread, not before this returns (script_idb.h; nothing:
        // it couldn't be done). Unset: in memory, for as long as this process.
        std::function<void(const std::string& url, std::string request, std::function<void(std::optional<std::string>)> done)> idb;
        // A page's WebSocket (ws: or wss:), carried by the browser: the handshake sends
        // `origin` (and the address's site's cookies, as the browser allows), offering
        // `protocols` (comma-separated). What becomes of it comes to `event` on this thread,
        // in order, the last always a Close. Null: it couldn't be started (an error, then
        // the close, for the page). Unset: none can open here.
        struct SocketEvent {
            enum Kind { Open, Message, Close } kind = Close;
            bool binary = false;      // Message: bytes, not text
            std::string data;         // Open: the protocol the server chose; Message: it; Close: the reason
            std::string extensions;   // Open
            uint16_t code = 1006;     // Close
            bool clean = false;       // Close: it closed as the protocol has it (else: it failed, an error first)
        };
        struct Socket {
            virtual ~Socket() = default;   // dropped: the connection goes (as a page leaving closes its own)
            virtual void send(bool binary, std::string data) = 0;
            virtual void close(uint16_t code, std::string reason) = 0;   // code 0: none given
        };
        std::function<std::shared_ptr<Socket>(const std::string& url, const std::string& origin, const std::string& protocols,
                                              std::function<void(SocketEvent)> event)> web_socket;
        // <video> and <audio>: what a page's script asks of one ("play", "pause", "seek"
        // to `value` seconds, "loop" and "rate" set to `value`, "load" again), and how it
        // is. Without them, media can't play (play() is refused).
        struct MediaState {
            bool loaded = false;   // its first frame and duration are in
            bool ended = false;
            double duration = 0, time = 0;
            uint32_t width = 0, height = 0;   // the video's own size
        };
        std::function<void(const Node* media, const std::string& op, double value)> media_control;
        std::function<std::optional<MediaState>(const Node* media)> media_state;
        // Web Audio (script_audio.h): what a page makes to be heard. `fill` gives the next
        // `frames` at `rate` a second, left and right in turn, from any thread, until what's
        // given back is let go of. Null: it mayn't be heard yet (nobody has clicked or typed
        // in the page). Unset: never.
        struct AudioOut {
            virtual ~AudioOut() = default;
            virtual void pause(bool on) = 0;   // held: silent, and `fill` isn't called
        };
        std::function<std::shared_ptr<AudioOut>(std::function<void(int16_t* stereo, size_t frames, int rate)> fill)> audio_out;
        // A sound file's bytes as samples, each speaker's by itself, at `rate` a second: given
        // on this thread, later. Nothing: it isn't one that can be read.
        std::function<void(std::string bytes, int rate, std::function<void(std::optional<std::vector<std::vector<float>>>)> done)> decode_audio;
        // The page's camera (navigator.mediaDevices.getUserMedia): asked for, and answered by
        // PageScript::cameraSays() once the user has said and its pictures come; let go of
        // when nothing on the page has it. Without them the page is refused one. A <video>
        // shows it by media_control's "camera" (1: from now on; 0: no longer).
        std::function<void()> camera_open, camera_close;
        // The page asks for the whole screen (requestFullscreen), or gives it back. False:
        // it may not have it (nobody has just clicked). Answered by fullScreenChanged().
        std::function<bool(bool on)> full_screen;
        // The page asks to hold the pointer (requestPointerLock), or lets it go. As above,
        // answered by pointerLockChanged(); then pointerMotion() tells how it moves.
        std::function<bool(bool on)> pointer_lock;
    };

    PageScript(Document& doc, Host host);
    ~PageScript();
    PageScript(const PageScript&) = delete;
    PageScript& operator=(const PageScript&) = delete;

    // Runs the page's scripts in document order, then DOMContentLoaded and load.
    // `source` gives an external script's text by its absolute address.
    void run(const std::function<std::optional<std::string>(const std::string& url)>& source);
    // The same a little at a time: begin, then runSome until it returns true, each time for
    // about so long (a script, once begun, is run through), with the event loop between.
    void begin(const std::function<std::optional<std::string>(const std::string& url)>& source);
    [[nodiscard]] bool runSome(double ms);

    // The user's doing, as events. Each returns false if a script cancelled the default.
    // (A click changes a checkbox or a radio button itself, and tells of it: its page hears of
    // the click with it changed.)
    bool click(Node* target, float page_x, float page_y);
    // A press begins a selection on it: selectstart. False: the page won't have it.
    bool selectionStarts(Node* target);
    // A right click: contextmenu (button 2). False: the page shows its own menu.
    bool contextMenu(Node* target, float page_x, float page_y);
    // The pointer moved over `target` from `from` (what it was over): mousemove, and
    // over/out, enter/leave when they differ. Pressed or let go: mousedown, mouseup.
    // While an element has the pointer (setPointerCapture), it's told in the target's place;
    // while a button's held over nothing (a drag out of the window), the page's root is.
    void pointerMoved(Node* target, Node* from, float page_x, float page_y);
    bool pointerPressed(Node* target, bool down, float page_x, float page_y, int button = 0);   // 0 left, 1 middle, 2 right
    // What click tells of the middle button.
    bool auxClick(Node* target, float page_x, float page_y);
    // The wheel turned, dx and dy in pixels (a pinch: with kCtrl, as other browsers tell it).
    // False: the page used it, so it doesn't scroll.
    bool wheel(Node* target, float page_x, float page_y, float dx, float dy);
    // Who would hear of that: a listener that may keep the page from scrolling, or one that's
    // only told (passive). Runs nothing and makes nothing: for asking in the middle of a script.
    enum class WheelHeard { Nobody, Told, MayKeep };
    [[nodiscard]] WheelHeard wheelHeard(const Node* target) const;
    // The keys held with whatever comes next from the pointer (1 Shift, 2 Ctrl, 4 Alt, 8 Super).
    void setModifiers(uint32_t modifiers);
    // Whether a pressed pointer goes on being told to the page wherever it is.
    [[nodiscard]] bool pointerHeld() const;
    // transitionend, animationstart and the like, at what it's of (pseudo 1 ::before, 2 ::after).
    void animationEvent(Node* target, const std::string& type, const std::string& name, float elapsed, int pseudo);
    // Typing goes to `to` now, from `from` (either null).
    void focusMoved(Node* from, Node* to);
    bool submit(Node* form, Node* submitter);
    // A form's fields as they were in the page, if its scripts, which are asked, don't mind.
    void reset(Node* form);
    void input(Node* control);
    // What's typed (or pasted, or deleted) in an editable box, by its InputEvent.inputType: the
    // page hears of it first (beforeinput) and may keep it from being done. `back`: this many
    // characters before the caret go for it (an input method's, put together further).
    // False: it wasn't done. `html`: what's pasted, with how it looks (copied()'s: whatever's in it,
    // nothing that runs is put in the page).
    bool edit(Node* host, const std::string& type, const std::string& data = {}, size_t back = 0, const std::string& html = {});
    // What's selected in the document `root` is of, as HTML: its text, and how that's marked.
    [[nodiscard]] std::string copied(const Node* root);
    // Ctrl+C (or X, `cut`; or the menu's) with the keyboard at `target`: the page hears of it first. It may
    // say what's copied instead (nothing, if both are empty), and then nothing's cut; none: as usual.
    struct Clip { std::string text, html; };
    [[nodiscard]] std::optional<Clip> copying(Node* target, bool cut);
    // Text about to be pasted in a field. False: the page does it itself, or doesn't want it.
    [[nodiscard]] bool pasting(Node* target, const std::string& text);
    // The caret or the selection may have moved in the field typed into: `selectionchange` and
    // `select` go to it, soon, if so.
    void selectionMoved();
    // A box of the page's that scrolls by itself was scrolled: it hears of it, soon.
    void boxScrolled(const Node* box);
    // What's selected of the page's text may have changed: the document hears of it, soon.
    void pageSelectionMoved();
    void change(Node* control);
    // Something typed in a text field, which had `was` in it: input is told, with what was done
    // (event.inputType, event.data). Its change is told once it's left, or with Enter
    // (`committed`), if by then it has something else in it.
    void typed(Node* field, const std::string& was, const std::string& type, const std::string& data);
    // An input method at work in it: `type` is compositionstart, compositionupdate or compositionend,
    // `data` what's put together so far. (What it changes is told by `typed`, as insertCompositionText.)
    // It ends too when the keyboard leaves the field, as it is then.
    void composition(Node* field, const std::string& type, const std::string& data);
    [[nodiscard]] bool composes(const Node* field) const;   // it has begun there, and not ended
    void committed(Node* field);
    // `evdev`: which key it is on the keyboard (0: not known), whatever it types.
    bool key(Node* target, bool down, const std::string& key, int key_code, uint32_t modifiers, int evdev = 0);
    void resized(float w, float h);
    // The page hidden (its tab behind another) or shown: document.hidden and
    // visibilityState say so, "visibilitychange" fires, and while hidden its timers run at
    // most once a second and its animation frames wait.
    void setHidden(bool hidden);
    // The user followed a link to elsewhere on the page: popstate and hashchange. Gives
    // which of the page's places in the history that is.
    size_t fragmentChanged(const std::string& url);
    // Back or forward to a place of this page's own, without loading: its address and
    // history.state are that one's, and popstate says so. False: it scrolls by itself
    // (history.scrollRestoration = "manual").
    bool traversed(size_t entry);
    void scrolled();
    // Before the page is left, or its tab closed: "beforeunload", at its window and its frames'.
    // True: it asks for the user to be asked first (something of theirs isn't saved). Never
    // before the user has clicked or typed in it. (It says nothing of its own for them to read:
    // browsers show words of theirs.) Whether it's left then is the browser's, as is asking only
    // once for each leaving.
    [[nodiscard]] bool asksBeforeLeaving();
    // Whether it could: something hears "beforeunload", and the user did something in it.
    // Nothing of the page's is run.
    [[nodiscard]] bool mayAskBeforeLeaving() const;
    // Laid out anew: what's observed (ResizeObserver, IntersectionObserver) is looked at
    // again, as a task. False: there's none, and nothing to come round for.
    bool laidOut();
    // The window covers the screen now, or no longer does (its asking, or the user's Esc).
    void fullScreenChanged(bool on);
    void pointerLockChanged(bool on);
    void pointerMotion(float dx, float dy);
    // A frame's page asks for the whole screen: its <iframe> is what's to be on it.
    void frameFullScreen(Node* iframe);
    // Opens or closes a <details>, as clicking its summary does, and says so with "toggle".
    void toggle(Node* details);
    // What became of a <video> or <audio> (see Host::media_control): "loadedmetadata"
    // (and the rest of its loading), "playing", "timeupdate", "ended", "error"; or
    // "autoplay", when one with the attribute can start.
    void mediaEvent(Node* media, const std::string& type);
    // What became of the camera asked for (Host::camera_open): "on", with its pictures' size;
    // a DOMException's name ("NotAllowedError"), if it can't be had; "ended", once it stops.
    void cameraSays(const std::string& what, uint32_t width = 0, uint32_t height = 0);
    // An image has come (or failed): "load" (or "error") at each <img> showing it.
    void imageLoaded(const std::string& url, bool ok);
    // The MediaSource a blob: URL was made for (URL.createObjectURL), with what its
    // SourceBuffers have been given: what a <video> showing that URL plays. Null if none.
    [[nodiscard]] std::shared_ptr<MediaSourceStreams> mediaSource(const std::string& url) const;
    // The MediaSource attached to this <video> or <audio>, if one is.
    [[nodiscard]] std::shared_ptr<MediaSourceStreams> mediaSourceOf(const Node* element) const;
    // The keys the page has given this <video> or <audio> for protected media (Encrypted
    // Media Extensions' setMediaKeys). When they change, Host::media_control hears "keys".
    [[nodiscard]] std::vector<MediaKey> mediaKeysOf(const Node* element) const;
    // A stylesheet has come (or failed): "load" (or "error") at each <link> that names it,
    // as a stylesheet or a style preload (loadCSS's onload switches rel to stylesheet).
    void sheetLoaded(const std::string& url, bool ok);

    // The event loop: due timers, then animation frames, then microtasks.
    // (`draw`: a frame's about to be drawn, so animation frames run too.)
    void tick(bool draw = true);
    // How long until something's due, in ms (none: nothing is).
    [[nodiscard]] std::optional<double> dueIn() const;
    [[nodiscard]] bool framesDue() const;
    // Between ticks, nobody having touched the page for `quiet_ms`: frees what its scripts
    // have left over, if that may be much. How long until it's worth asking again, in ms
    // (none: not before they've run again).
    std::optional<double> rest(double quiet_ms);
    // While its own scripts run (runSome): one that hasn't come is waited for.
    [[nodiscard]] bool waitingForScript() const;
    [[nodiscard]] bool busy() const;   // timers or frames waiting
    // Whether the tree or a control changed since last asked: time to lay out again.
    bool takeDirty();
    // Since it was last asked: the elements whose style attributes have changed, and whether
    // anything else has (for styling only those again).
    // (`attributes`: elements with other attributes changed, or the text right in them.)
    // (`sheets`: whether a style sheet's element was put in or taken out too; without it,
    // that counts as anything else.)
    bool takeChanges(std::vector<const Node*>& style_attributes, std::vector<const Node*>& attributes, bool* sheets = nullptr);
    // As takeChanges would, leaving them: null if anything else has.
    [[nodiscard]] const std::vector<const Node*>* onlyStyleAttributes() const;
    // No style sheet put in, taken out or changed since the changes were last taken.
    [[nodiscard]] bool sameSheets() const;
    // The elements changed in since the changes were last taken (their attributes, the text
    // right in them, which elements are in them), when that's all that has changed.
    // A blob: URL's bytes and MIME type, if the page made one of a Blob it hasn't revoked
    // (for an <img> of one: its bytes only the page has).
    bool blobBytes(const std::string& url, std::string& bytes, std::string& type);
    // The document of an <iframe> with nothing loaded in it, once a script has put
    // something there (contentDocument, document.write): its node, kept with the page's,
    // and how many times it's been changed. Null if none. Events at what's in it are this
    // script's to hear (click() and the rest).
    [[nodiscard]] Node* frameDocument(const Node* iframe, uint64_t* changes = nullptr) const;
    // How many times any of those has been changed; and whether a node is in one.
    [[nodiscard]] uint64_t frameChanges() const;
    [[nodiscard]] bool inFrame(const Node* n) const;
    // Whether a canvas has been drawn on since this was last asked (not a change in any
    // element, but one that shows).
    bool takeCanvasDrawn();
    // Whether anything has changed since the changes were last taken, but what canvases show.
    [[nodiscard]] bool changedElements() const;
    [[nodiscard]] const std::vector<const Node*>* onlyChangedIn() const;
    // The same, without forgetting it (a script asking where something is now).
    [[nodiscard]] bool dirty() const;
    // A <canvas>'s pixels as its scripts drew them, and a number that changes whenever
    // they do (null: nothing was drawn on it).
    [[nodiscard]] std::shared_ptr<const Raster> canvasImage(const Node* canvas, uint64_t& version) const;
    // A WebGL canvas's, left on the GPU: the image its newest finished frame is in, and
    // a number that changes with what's in it. None if it's not to be had so (canvasImage()
    // then). Asked as the page is painted: that image isn't drawn in until the next time.
    struct GpuFrame {
        std::shared_ptr<GpuImage> image;
        uint64_t version = 0;
        bool premultiplied = false;
    };
    [[nodiscard]] std::optional<GpuFrame> canvasOnGpu(const Node* canvas) const;
    // The language pages are told the person reads: "ko", "en" (any other: "en"). For pages
    // opened from now on.
    static void setLanguage(std::string_view language);
    // Where such images come from: the painter's (none till it's set).
    static void setGpuImages(std::function<std::shared_ptr<GpuImage>(uint32_t width, uint32_t height)> make);

    // A message posted to this page's window: from the page it's framed in (from_frame null,
    // `origin` the page's), or from its frame `from_frame` (an <iframe> of this page).
    static void dropPorts(const CrossMessage& m);   // (CrossMessage's own: its ports that never arrived)
    void receiveMessage(std::shared_ptr<const CrossMessage> message, const std::string& origin, const Node* from_frame);
    // A message from another frame of this frame's page, the one named `from_name` (its
    // event's source is parent.frames[from_name]).
    void receiveSiblingMessage(std::shared_ptr<const CrossMessage> message, const std::string& origin, const std::string& from_name);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace fbx::xweb
