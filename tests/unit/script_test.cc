// A page's scripts against its tree: the DOM, events, timers and forms, as pages use them.

#include <zlib.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <thread>

#include "xweb/dom.h"
#include "xweb/forms.h"
#include "xweb/html_parser.h"
#include "../../src/idb_store.h"
#include "xweb/script.h"
#include "xweb/style.h"
#include "xweb/text_places.h"
#include "shared/web_identity.h"

using namespace fbx::xweb;

namespace {

// Under the memory checker (a build without optimising, too) a worker takes seconds to start.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
constexpr int kSlower = 10;
#else
constexpr int kSlower = 1;
#endif
#else
constexpr int kSlower = 1;
#endif

struct Page {
    std::unique_ptr<Document> doc;
    FormState forms;
    std::string console;
    std::string navigated, refused;
    std::vector<std::string> opened;   // window.open's, as the browser was asked
    std::vector<const Node*> activated, submitted;
    std::vector<std::pair<const Node*, size_t>> let_go;   // and how many attributes each still had when told
    const Node* submitted_by = nullptr;
    std::vector<std::string> fetched;
    std::vector<std::function<void()>> pending;   // network answers, delivered by deliver()
    std::map<const Node*, PageScript::Host::MediaState> media;   // a pretend player's, by element
    std::string media_ops;
    int breaths = 0;   // how often the window could draw between
    std::optional<PageScript::Host::PageSelection> selected;
    std::pair<float, float> box_at;   // how far #scrolls is scrolled   // of the page's text, as a browser has it
    // What's left over collected, as it is once the page has been quiet for a while.
    void collected() {
        for (int i = 0; i < 40 && script->busy(); ++i) script->tick();
        ASSERT_TRUE(script->rest(60'000).has_value());   // (not right after it has loaded)
        std::this_thread::sleep_for(std::chrono::milliseconds(3100));
        EXPECT_TRUE(rested());
    }
    // A collection, then what it found dead freed in as many turns as it takes (a few ms each).
    bool rested() {
        for (int i = 0; i < 1000; ++i) {
            const auto again = script->rest(60'000);
            if (!again) return true;
            if (*again > 100) return false;
        }
        return false;
    }
    void deliver() {
        while (!pending.empty()) {
            auto todo = std::move(pending);
            pending.clear();
            for (auto& f : todo) f();
        }
    }
    std::unique_ptr<PageScript> script;

    std::string clip;
    bool may_copy = true;
    explicit Page(const std::string& html, const std::string& external = "") {
        doc = parseHtml(html);
        PageScript::Host host;
        host.url = "https://example.org/dir/page.html";
        host.base = host.url;
        host.forms = &forms;
        host.breathe = [this] { ++breaths; };
        host.console = [this](std::string_view level, const std::string& text) { console += std::string(level) + ":" + text + "\n"; };
        host.navigate = [this](const std::string& url) { navigated = url; };
        host.open_window = [this](const std::string& url) { opened.push_back(url); };
        host.rect = [](const Node*) { return std::optional<ElementRect>(ElementRect{10, 20, 300, 40}); };
        // A pretend text layout: every text node one line 100px wide at (10, 20).
        host.text_rects = [](const Node*) { return std::vector<ElementRect>{ElementRect{10, 20, 100, 16}}; };
        host.page_selection = [this] { return selected; };
        host.scrolled_box = [this](const Node* n) -> std::optional<PageScript::Host::ScrolledBox> {
            if (!n->attr("id") || *n->attr("id") != "scrolls") return std::nullopt;
            return PageScript::Host::ScrolledBox{box_at.first, box_at.second, 300, 900};
        };
        host.scroll_box = [this](const Node* n, float left, float top, bool) {
            const std::pair<float, float> to{std::min(left, 200.0f), std::min(top, 800.0f)};
            if (n->attr("id") && *n->attr("id") == "scrolls" && std::exchange(box_at, to) != to) script->boxScrolled(n);
        };
        host.copy_text = [this](const std::string& text, const std::string& html) { clip = text + (html.empty() ? "" : " as " + html); return may_copy; };
        host.select_page = [this](const Node*, const PageScript::Host::PageSelection* s) {
            selected = s ? std::optional(*s) : std::nullopt;
            if (selected) selected->text = "as drawn";
        };
        // A pretend style: each element's display is its id, and it's red.
        host.computed_style = [](const Node* n) {
            auto m = std::make_shared<std::unordered_map<std::string, std::string>>();
            if (const std::string* id = n->attr("id")) (*m)["display"] = *id;
            (*m)["background-color"] = "rgb(255, 0, 0)";
            return std::shared_ptr<const std::unordered_map<std::string, std::string>>(m);
        };
        host.activate = [this](const Node* n) { activated.push_back(n); };
        host.let_go = [this](const std::vector<const Node*>& nodes) {
            for (const Node* n : nodes) let_go.emplace_back(n, n->attrs.size());
        };
        // A stylesheet already fetched: here.css.
        host.sheet_state = [](const std::string& url) -> std::optional<bool> {
            if (url == "https://example.org/here.css") return true;
            return std::nullopt;
        };
        // Canvas text in a pretend font: 5px a character, 8 above the baseline, 2 below, solid.
        host.canvas_text = [](const std::string& text, const std::string&, float scale, bool render) {
            PageScript::Host::CanvasText t;
            t.advance = 5.0f * static_cast<float>(text.size());
            t.ascent = 8;
            t.descent = 2;
            if (render) {
                t.mask.width = static_cast<uint32_t>(t.advance * scale);
                t.mask.height = static_cast<uint32_t>(10 * scale);
                t.mask.rgba.assign(static_cast<size_t>(t.mask.width) * t.mask.height * 4, 255);
            }
            return std::optional<PageScript::Host::CanvasText>(t);
        };
        host.refused = [this](const Node* n, const std::string& why) { refused = *n->attr("id") + ": " + why; };
        host.submit = [this](const Node* n, const Node* by) { submitted.push_back(n), submitted_by = by; };
        // A network that answers at once, from a table; what was asked is kept.
        host.fetch = [this](const PageScript::Host::Request& r, std::function<void(PageScript::Host::Response)> done) {
            std::string hs;
            for (const auto& [k, v] : r.headers) hs += k + "=" + v + ";";
            fetched.push_back(r.method + " " + r.url + " " + r.content_type + " " + r.body + " [" + hs + "] cookies=" + (r.cookies ? "yes" : "no"));
            PageScript::Host::Response res;
            const auto answer = [&](int status, std::string type, std::string body, std::vector<std::pair<std::string, std::string>> headers = {}) {
                res.ok = true;
                res.status = status;
                res.url = r.url;
                res.content_type = type;
                res.body = std::move(body);
                headers.emplace_back("content-type", res.content_type);
                res.headers = std::move(headers);
            };
            if (r.url == "https://example.org/dir/data.json") answer(200, "application/json", R"({"items":[1,2,3],"name":"x"})", {{"x-secret", "s"}});
            else if (r.url == "https://example.org/dir/model.xml") answer(200, "application/xml", R"(<?xml version="1.0"?><m><p x="1"/><p x="2"/><f/></m>)", {});
            else if (r.url == "https://example.org/api") answer(201, "text/plain", "made " + r.body);
            else if (r.url == "https://example.org/missing") answer(404, "text/html", "nope");
            else if (r.url == "https://api.other.test/open") answer(200, "text/plain", "open data", {{"access-control-allow-origin", "*"}, {"x-shown", "1"}, {"x-hidden", "2"}, {"access-control-expose-headers", "x-shown"}});
            else if (r.url == "https://api.other.test/closed") answer(200, "text/plain", "private");
            else if (r.url == "https://api.other.test/rw" && r.method == "OPTIONS")
                answer(204, "", "", {{"access-control-allow-origin", "https://example.org"}, {"access-control-allow-methods", "PUT"}, {"access-control-allow-headers", "x-token"}});
            else if (r.url == "https://api.other.test/rw") answer(200, "text/plain", "put ok", {{"access-control-allow-origin", "https://example.org"}});
            else res.error = "unreachable";
            pending.push_back([done, res] { done(res); });
        };
        host.media_control = [this](const Node*, const std::string& op, double value) {
            std::ostringstream v;
            v << value;
            media_ops += op + "(" + v.str() + ") ";
        };
        host.media_state = [this](const Node* n) -> std::optional<PageScript::Host::MediaState> {
            const auto it = media.find(n);
            return it == media.end() ? PageScript::Host::MediaState{} : it->second;
        };
        // A synchronous request: the same answers, at once.
        host.fetch_sync = [this, fetch = host.fetch](const PageScript::Host::Request& r) {
            std::optional<PageScript::Host::Response> got;
            fetch(r, [&got](PageScript::Host::Response res) { got = std::move(res); });
            auto now = std::move(pending.back());
            pending.pop_back();
            now();
            return got;
        };
        // Scripts not fetched ahead, as a page's own fetch would bring them, a task later.
        host.fetch_script = [this](const std::string& url, const std::string&, bool, std::function<void(std::optional<std::string>)> done) {
            std::optional<std::string> body;
            if (url == "https://example.org/dir/chunk.js") body = "console.log('chunk ran', typeof window.chunkFlag); window.chunkLoaded = true;";
            pending.push_back([done, body] { done(body); });
        };
        if (more) more(host);
        script = std::make_unique<PageScript>(*doc, host);
        script->run([external](const std::string& url) -> std::optional<std::string> {
            if (url == "https://example.org/dir/lib.js") return external;
            if (url == "https://example.org/dir/mod.js") return std::string("export const word = 'module'; export default (s) => s.toUpperCase();");
            if (url == "https://example.org/vendor/dep.js") return std::string("export const dep = 'mapped';");
            return std::nullopt;
        });
    }

    static inline std::function<void(PageScript::Host&)> more;   // what a test sets besides

    Node* byId(const std::string& id) {
        std::vector<Node*> todo{doc->root()};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (n->isElement())
                if (const std::string* v = n->attr("id"); v && *v == id) return n;
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
        return nullptr;
    }

    std::string body() { return serializeChildren(*doc->body()); }
};

TEST(Script, AFormSentFromItsOwnEventsIsSentOnce) {
    Page p(R"(<!DOCTYPE html><body><form id=f action=/go><input name=a value=1></form><script>
        const f = document.getElementById('f'); let asked = 0, told = 0;
        f.addEventListener('submit', () => { asked++; f.requestSubmit(); });
        f.addEventListener('formdata', () => { told++; f.submit(); f.requestSubmit(); });
        f.requestSubmit(); console.log(asked, told); f.submit(); console.log(asked, told);
        </script>)");
    EXPECT_EQ(p.console, "log:1 1\nlog:1 2\n");
    EXPECT_EQ(p.submitted.size(), 2u);
}

TEST(Script, TheKeyboardGoesWhereAPageAsks) {
    Page::more = [](PageScript::Host& host) {
        FormState* forms = host.forms;
        host.focus = [forms](const Node* n) { forms->moveTo(n); };
        host.blur = [forms](const Node*) { forms->moveTo(nullptr); };
    };
    {
        Page p(R"HTML(<!DOCTYPE html><body><input id=h type=hidden autofocus><input id=x autofocus disabled><input id=a><input id=b autofocus>
            <dialog id=d><p>?</p><button id=no tabindex=-1>n</button><button id=ok>ok</button><input id=q></dialog>
            <dialog id=e><button id=c>c</button><input id=r autofocus></dialog>
            <b id=t1 onclick="d.showModal()">1</b><b id=t2 onclick="d.close()">2</b><b id=t3 onclick="e.showModal()">3</b><script></script>)HTML");
        for (int i = 0; i < 3; ++i) p.script->tick();
        EXPECT_EQ(p.forms.focused, p.byId("b"));
        p.script->click(p.byId("t1"), 1, 1);
        EXPECT_EQ(p.forms.focused, p.byId("ok"));
        p.script->click(p.byId("t2"), 1, 1);
        EXPECT_EQ(p.forms.focused, p.byId("b"));
        p.script->click(p.byId("t3"), 1, 1);
        EXPECT_EQ(p.forms.focused, p.byId("r"));
    }
    {   // (A script has been there first.)
        Page p(R"HTML(<!DOCTYPE html><body><input id=a><input id=b autofocus><script>a.focus()</script>)HTML");
        for (int i = 0; i < 3; ++i) p.script->tick();
        EXPECT_EQ(p.forms.focused, p.byId("a"));
    }
    Page::more = nullptr;
}

TEST(Script, ADialogsOwnButtonsCloseIt) {
    static int sent;
    sent = 0;
    Page::more = [](PageScript::Host& host) { host.submit = [](const Node*, const Node*) { ++sent; }; };
    Page p(R"HTML(<!DOCTYPE html><body><dialog id=d><form id=f method=dialog><button id=ok value=yes>ok</button><button id=no>no</button>
        <button id=on formmethod=get>on</button></form></dialog><form id=g method=dialog></form>
        <b id=t onclick="d.showModal()">1</b><b id=u onclick="f.requestSubmit(ok)">2</b><b id=w onclick="f.submit()">3</b><script>
        d.addEventListener('close', () => console.log('closed', d.open, d.returnValue));
        let stop = true;
        f.addEventListener('submit', (e) => { if (stop) e.preventDefault(); stop = false; });</script>)HTML");
    const auto open = [&] { return p.byId("d")->attr("open") != nullptr; };
    p.script->click(p.byId("t"), 1, 1);
    EXPECT_FALSE(p.script->submit(p.byId("f"), p.byId("ok")));   // (its page is against it)
    EXPECT_TRUE(open());
    EXPECT_FALSE(p.script->submit(p.byId("f"), p.byId("ok")));
    EXPECT_FALSE(open());
    p.script->click(p.byId("t"), 1, 1);
    EXPECT_FALSE(p.script->submit(p.byId("f"), p.byId("no")));   // (no value of its own: the answer stays)
    EXPECT_FALSE(open());
    p.script->click(p.byId("t"), 1, 1);
    p.script->click(p.byId("u"), 1, 1);
    EXPECT_FALSE(open());
    p.script->click(p.byId("t"), 1, 1);
    p.script->click(p.byId("w"), 1, 1);
    EXPECT_FALSE(open());
    EXPECT_EQ(sent, 0);
    EXPECT_FALSE(p.script->submit(p.byId("g"), nullptr));        // (in no dialog: nothing)
    EXPECT_TRUE(p.script->submit(p.byId("f"), p.byId("on")));    // (this button really sends it)
    for (int i = 0; i < 3; ++i) p.script->tick();
    EXPECT_EQ(p.console, "log:closed false yes\nlog:closed false yes\nlog:closed false yes\nlog:closed false yes\n");
    Page::more = nullptr;
}

TEST(Script, ButtonsOpenAndCloseBoxesByThemselves) {
    Page p(R"HTML(<!DOCTYPE html><body><p id=out>x</p>
        <button id=open commandfor=d command=show-modal><i id=in>open</i></button><button id=own commandfor=d command=--shake>own</button>
        <button id=odd commandfor=d command=explode>odd</button>
        <dialog id=d closedby=any><button id=shut commandfor=d command=close value=bye>shut</button><b id=menu onclick="m.showPopover()">more</b><div id=m popover>menu</div></dialog><script>
        const d = document.getElementById('d'), m = document.getElementById('m');
        d.addEventListener('command', (e) => console.log(e.command, e.source.id, e instanceof CommandEvent));
        d.addEventListener('close', () => console.log('closed', d.returnValue));
        console.log('commandForElement' in HTMLButtonElement.prototype, document.getElementById('open').commandForElement === d, document.getElementById('odd').command === '');
        </script>)HTML");
    const auto open = [&] { return p.byId("d")->attr("open") != nullptr; };
    const auto settle = [&] { for (int i = 0; i < 3; ++i) p.script->tick(); };
    p.script->click(p.byId("in"), 1, 1);
    EXPECT_TRUE(open());                                  // (and the press that opened it didn't close it)
    p.script->click(p.byId("shut"), 1, 1);
    settle();
    EXPECT_FALSE(open());
    p.script->click(p.byId("own"), 1, 1);
    p.script->click(p.byId("odd"), 1, 1);
    EXPECT_EQ(p.console, "log:true true true\nlog:show-modal open true\nlog:close shut true\nlog:closed bye\nlog:--shake own true\n");
    // Escape: the menu over it, then it.
    p.script->click(p.byId("open"), 1, 1);
    p.script->click(p.byId("menu"), 1, 1);
    EXPECT_TRUE(p.byId("m")->popover_open);
    p.script->key(nullptr, true, "Escape", 27, 0, 1);
    EXPECT_FALSE(p.byId("m")->popover_open);
    EXPECT_TRUE(open());
    p.script->key(nullptr, true, "Escape", 27, 0, 1);
    EXPECT_FALSE(open());
}

TEST(Script, AButtonThatOpensSomethingSendsNoForm) {
    Page p(R"HTML(<!DOCTYPE html><body><form><button commandfor=d command=show-modal>a</button><button commandfor=d type=submit>b</button><button>c</button>
        <button type=odd>d</button><button type=reset command=--x>e</button></form><dialog id=d></dialog><script>
        console.log([...document.querySelectorAll('button')].map((b) => b.type).join());</script>)HTML");
    EXPECT_EQ(p.console, "log:button,submit,submit,submit,reset\n");
}

TEST(Script, AScrolledBoxTellsOnceItRests) {
    Page p(R"HTML(<!DOCTYPE html><body onscrollend="console.log('body', 'onscrollend' in window)"><div id=scrolls style="overflow:auto"></div><script>
        const b = document.getElementById('scrolls'); let n = 0, m = 0;
        b.addEventListener('scroll', () => n++);
        b.addEventListener('scrollend', (e) => console.log('rests', ++m, n > 0, e.bubbles));
        document.addEventListener('scrollend', (e) => console.log('page rests', e.bubbles));
        b.scrollTo(0, 10);</script>)HTML");
    for (int i = 0; i < 3; ++i) {   // (still going)
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        p.box_at.second += 10;
        p.script->boxScrolled(p.byId("scrolls"));
        p.script->tick();
    }
    EXPECT_EQ(p.console, "");
    p.script->scrolled();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    p.script->tick();
    EXPECT_EQ(p.console, "log:rests 1 true false\nlog:page rests true\nlog:body true\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    p.script->tick();
    EXPECT_EQ(p.console.find("rests 2"), std::string::npos);
}

TEST(Script, AFormIsSentWithWhatItsPageAdds) {
    Page p(R"HTML(<!DOCTYPE html><body><form id=f action=/go><input name=a value=1><x-stars id=x name=stars></x-stars><input name=b value=2>
        <button id=k name=k value=save formaction=/save>s</button><input type=image id=i name=i></form><form id=g action=/other><input name=q value=1></form>
        <button id=o>o</button>
        <b id=t1 onclick="f.requestSubmit(by('k'))">1</b>
        <b id=t2 onclick="by('x').i.setFormValue('5'); f.addEventListener('formdata', (e) => { e.formData.append('token', 't 1'); e.formData.delete('b'); })">2</b>
        <b id=t3 onclick="f.method = 'post'; f.enctype = 'multipart/form-data'; f.addEventListener('formdata', (e) => e.formData.append('file', new File([new Uint8Array([65, 0, 66])], 'x.bin', {type: 'a/b'}))); f.submit()">3</b>
        <script>
        customElements.define('x-stars', class extends HTMLElement { static formAssociated = true; constructor() { super(); this.i = this.attachInternals(); } });
        const f = document.getElementById('f'), by = (id) => document.getElementById(id);
        f.addEventListener('submit', (e) => console.log('submit', e.submitter && e.submitter.id));
        try { f.requestSubmit(by('o')) } catch (e) { console.log(e.name) }
        try { f.requestSubmit(by('x')) } catch (e) { console.log(e.name) }
        </script>)HTML");
    EXPECT_EQ(p.console, "log:NotFoundError\nlog:TypeError\n");
    const auto url = [&](const char* form, const char* by) {
        const auto sent = submitForm(p.byId(form), by ? p.byId(by) : nullptr, p.forms, "https://example.org/", "utf-8");
        return sent ? sent->url : std::string("nothing");
    };
    // Nothing of its page's own: what's in the fields.
    p.script->click(p.byId("t1"), 1, 1);
    EXPECT_EQ(p.submitted_by, p.byId("k"));
    EXPECT_EQ(p.forms.told_form, nullptr);
    EXPECT_EQ(url("f", "k"), "https://example.org/save?a=1&b=2&k=save");
    // A custom element's value, in its place; the page's own additions; the picture that was pressed.
    p.script->click(p.byId("t2"), 1, 1);
    EXPECT_TRUE(p.script->submit(p.byId("f"), p.byId("i")));
    EXPECT_EQ(url("f", "i"), "https://example.org/go?a=1&stars=5&i.x=0&i.y=0&token=t+1");
    EXPECT_EQ(url("g", nullptr), "https://example.org/other?q=1");   // (another form's own)
    // A file it adds, all of it.
    p.script->click(p.byId("t3"), 1, 1);
    const auto sent = submitForm(p.byId("f"), nullptr, p.forms, "https://example.org/", "utf-8");
    ASSERT_TRUE(sent);
    EXPECT_NE(sent->body.find(std::string("name=\"file\"; filename=\"x.bin\"\r\nContent-Type: a/b\r\n\r\nA\0B\r\n", 57)), std::string::npos) << sent->body;
    // Without a say in it any more, the fields again.
    EXPECT_TRUE(p.script->submit(p.byId("g"), nullptr));
    EXPECT_EQ(p.forms.told_form, nullptr);
}

}  // namespace

// Interfaces: their members are on the prototypes, where consent scripts look (pytorch.org).
// relList, sandbox and the rest are DOMTokenLists as classList is: its prototype's methods
// work on them (pytorch.org's consent script takes them from there).
TEST(Interfaces, TokenListsAreOneKind) {
    Page p("<!DOCTYPE html><body><a id=a rel='x y x'>l</a><iframe id=f sandbox='allow-forms'></iframe><script>"
           "const a = document.getElementById('a'), r = a.relList, P = DOMTokenList.prototype;"
           "console.log(r instanceof DOMTokenList, r === a.relList, P.contains.call(r, 'y'), r.length, r[1], [...r].join('|'));"
           "P.add.call(r, 'z'); r.replace('x', 'z'); console.log(a.rel, r[0], r[2], r.toggle('y'), a.getAttribute('rel'), Object.getOwnPropertyNames(r).join());"
           "r.value = 'q'; console.log(a.rel, document.getElementById('f').sandbox.contains('allow-forms'), a.getAttribute('class'));"
           "a.classList = 'm n'; console.log(a.className, a.classList.length); try { a.classList.supports('m') } catch (e) { console.log(e.name) }"
           "</script>");
    EXPECT_EQ(p.console, "log:true true true 2 y x|y\nlog:z y z undefined false z 0\nlog:q true null\nlog:m n 2\nlog:TypeError\n");
}

// A document a script made is written to, opened and asked for its forms on its own: what
// was written went into the page (pytorch.org's consent script checks each innerHTML so).
TEST(Interfaces, MadeDocumentsAreWrittenToThemselves) {
    Page p("<!DOCTYPE html><body><p>page</p><form></form><script>"
           "const d = document.implementation.createHTMLDocument(''); const D = Document.prototype;"
           "D.open.call(d); D.write.call(d, '<select id=s></sel'); D.write.call(d, 'ect><b>x</b>'); D.close.call(d);"
           "console.log(d.body.innerHTML, d.forms.length, document.forms.length, document.body.children.length, document.getElementById('s'));"
           "d.write('<form></form>'); console.log(d.body.innerHTML, d.forms.length);"
           "const g = document.implementation.createDocument('http://www.w3.org/2000/svg', 'svg');"
           "console.log(g.documentElement.localName, g.documentElement.namespaceURI, document.implementation.createDocument(null, '').documentElement);"
           "</script>");
    EXPECT_EQ(p.console, "log:<select id=\"s\"></select><b>x</b> 0 1 3 null\nlog:<form></form> 1\nlog:svg http://www.w3.org/2000/svg null\n");
}

// The same as the site's server hears (xfetch sends shared::kWebUserAgent).
TEST(Navigator, SaysTheBrowsersOneName) {
    Page p("<!DOCTYPE html><body><script>console.log(navigator.userAgent); console.log('Mozilla/' + navigator.appVersion === navigator.userAgent);</script>");
    EXPECT_EQ(p.console, "log:" + std::string(fbx::shared::kWebUserAgent) + "\nlog:true\n");
}

// What a script may leave out, get wrong or do before the page is there, and what it gets:
// each line says what it is, and only what's wrong is told.
TEST(Script, StylesFieldsAndMarkupAsBrowsersHaveThem) {
    Page p(R"HTML(<!DOCTYPE html><body><div id=d style="color:red;width:10px;margin:1px !important">t</div><details id=de><summary>s</summary>x</details><input id=nn type=number value=3>
<script>const L=(n,f,w)=>{let v;try{v=f()}catch(e){v='! '+e}const S=(x)=>typeof x==='object'&&x?JSON.stringify(x):String(x);if(S(v)!==S(w))console.log(n+' = '+S(v)+' want '+S(w))};
const d=document.getElementById('d'),s=d.style,de=document.getElementById('de'),nn=document.getElementById('nn');
L('NaNpx',()=>{s.width=NaN+'px';return s.width},'10px');
        L('undefinedpx',()=>{s.width='undefinedpx';return s.width},'10px');
        L('bare',()=>{s.width=5;return s.width},'10px');
        L('0',()=>{s.width=0;return s.width},'0px');
        L('auto',()=>{s.width='auto';return s.width},'auto');
        L('calc',()=>{s.width='calc(100% - 5px)';return s.width},'calc(100% - 5px)');
        L('fit',()=>{s.width='fit-content';return s.width},'fit-content');
        L('empty',()=>{s.width='';return s.width},'');
        L('var',()=>{s.width='var(--x)';return s.width},'var(--x)');
        L('bare margin',()=>{s.margin='1 2';return s.margin},'1px');
        L('semi',()=>{s.height='5px;';return s.height},'');
        L('pct',()=>{s.height='50%';return s.height},'50%');
        L('minus',()=>{s.left='-5px';return s.left},'-5px');
L('zork',()=>{s.color='zork';return s.color},'red');for(const c of ['blue','rgb(170, 187, 204)','rgb(1, 2, 3)','rgb(0, 128, 0)','oklch(0.5 0.1 20)','currentColor','transparent','inherit','color-mix(in srgb, red, blue)','var(--q)','rebeccapurple','Canvas','ButtonText','light-dark(red, blue)','rgba(18, 52, 86, 0.47)'])L('color '+c,()=>{s.color='red';s.color=c;return s.color},c);
L('hsl',()=>{s.color='hsl(120 100% 25%)';const a=s.color;s.color='hsla(-120, 100%, 50%, .5)';return a+s.color},'rgb(0, 128, 0)rgba(0, 0, 255, 0.5)');
L('hash bad',()=>{s.color='red';s.color='#12';return s.color},'red');
L('important',()=>{s.setProperty('display','none','important');return s.display+s.getPropertyPriority('display')+s.getPropertyValue('display')},'noneimportantnone');
        L('attr',()=>/display: none !important;/.test(d.getAttribute('style')),true);
        L('prio margin',()=>s.getPropertyPriority('margin')+s.marginLeft,'important1px');
        L('remove side',()=>{s.marginLeft='';return s.marginTop+s.getPropertyPriority('margin-top')+s.marginLeft},'1pximportant');
        L('! in value',()=>{s.display='block !important';return s.display},'none');
        L('odd priority',()=>{s.setProperty('display','block','x');return s.display},'none');
        L('replace',()=>{s.display='block';return s.display+s.getPropertyPriority('display')},'block');
        L('undefined priority',()=>{s.setProperty('display','flex',undefined);return s.display},'flex');
        L('custom any',()=>{s.setProperty('--k','{a:1}');return s.getPropertyValue('--k')},'{a:1}');
        L('bg url',()=>{s.backgroundImage='url(data:image/png;base64,AA!)';return s.backgroundImage},'url(data:image/png;base64,AA!)');
        L('font-size',()=>{s.fontSize='12';return s.fontSize},'');
        L('line-height',()=>{s.lineHeight='1.5';return s.lineHeight},'1.5');
        L('zIndex',()=>{s.zIndex=5;return s.zIndex},'5');
        L('opacity',()=>{s.opacity=.5;return s.opacity},'0.5');
L('outer',()=>{const p=document.createElement('div');p.innerHTML='<b>1</b><u>3</u>';p.firstChild.outerHTML='<i>2</i>x';return p.innerHTML},'<i>2</i>x<u>3</u>');
        L('outer tr',()=>{const p=document.createElement('table');p.innerHTML='<tbody><tr><td>1</table>';p.rows[0].outerHTML='<tr><td>9</td></tr>';return p.rows[0].textContent},'9');
        L('outer top',()=>{try{document.documentElement.outerHTML='x'}catch(e){return e.name}},'NoModificationAllowedError');
        L('outer none',()=>{const p=document.createElement('p');p.outerHTML='x';return p.outerHTML},'<p></p>');
L('normalize',()=>{const p=document.createElement('p');p.append('a','b','',document.createElement('b'),'','c','d');p.childNodes[3].append('x','y');p.normalize();return p.childNodes.length+p.innerHTML+p.childNodes[1].childNodes.length},'3ab<b>xy</b>cd1');
for(const [v,w] of [['abc',''],['12','12'],['-1.5e3','-1.5e3'],['1.',''],['.5','.5'],['1,000',''],['','']])L('number '+v,()=>{nn.value=v;return nn.value},w);
L('detached form',()=>{const f=document.createElement('form');f.innerHTML='<input name=k value=5><input type=radio name=z value=1><input type=radio name=z value=2 checked>';return [f.k.value,f.z.value,f.elements.length,new URLSearchParams(new FormData(f))].join()},'5,2,3,k=5&z=2');
for(const [n,l,w,o] of [[950,'en','950'],[1234,'en','1.2K'],[12345,'en','12K'],[999999,'en','1M'],[1500000,'en','1.5M'],[12345,'ko','1.2만'],[1234,'ko','1.2천'],[12345678,'ko','1235만'],[123456789,'ko','1.2억'],[12345,'en','12.3K',{maximumFractionDigits:1}],[9.96,'en','10'],[-1234,'en','-1.2K']])L('compact '+n+l,()=>new Intl.NumberFormat(l,{notation:'compact',...o}).format(n),w);
L('canvas',()=>{const c=document.createElement('canvas').getContext('2d');c.fillStyle='#F0a';return c.fillStyle+(c.measureText('a') instanceof TextMetrics)+c.measureText('ab').width},'#ff00aatrue10');

        console.log('done');</script>)HTML");
    EXPECT_EQ(p.console, "log:done\n");
}

TEST(Script, LinksSelectorsFilesAndShapesAsBrowsersHaveThem) {
    Page p(R"HTML(<!DOCTYPE html><html lang=ko-KR><body><p id=p>x</p><map name=m><area></map><button id=b disabled>b</button><input type=file id=fi>
<svg id=s width=200 height=100 viewBox="0 0 200 100"><rect id=r x=5 y=6 width=20 height=10 /><circle id=c cx=50 cy=50 r=10 /><g id=g transform="translate(10,20) scale(2)"><line x1=0 y1=0 x2=5 y2=5 /><g transform="rotate(90)"><rect width=4 height=2 /></g></g><text id=t x=10 y=30 text-anchor=middle style="font-size:10px">abcd</text><path id=pa d="M0 0 C 0 10 10 10 10 0"/><g id=e></g><rect id=pc width="50%" height=5 /></svg>
<script>const L=(n,f,w)=>{let v;try{v=f()}catch(e){v='! '+e}const S=(x)=>typeof x==='object'&&x?JSON.stringify(x):String(x);if(S(v)!==S(w))console.log(n+' = '+S(v)+' want '+S(w))};
const $=(x)=>document.getElementById(x),R=x=>Math.round(x*10)/10,B=e=>{const b=$(e).getBBox();return [R(b.x),R(b.y),R(b.width),R(b.height)]};
L('a text',()=>{const a=document.createElement('a');a.href='/z';return ''+a+`${a}`},'https://example.org/zhttps://example.org/z');
        L('disabled',()=>{let e=0;$('b').onclick=()=>e++;$('b').click();return e},0);
        L('enabled',()=>{let e=0;$('b').disabled=false;$('b').onclick=()=>e++;$('b').click();return e},1);
for(const [q,w] of [['ko',true],['ko-KR',true],['k',false],['en',false],['en,ko',true],['KO',true],['"ko"',true]])L('lang '+q,()=>$('p').matches(`:lang(${q})`),w);
        L('dir',()=>[$('p').matches(':dir(ltr)'),$('p').matches(':dir(rtl)')],[true,false]);
for(const [v,w] of [['a','InvalidCharacterError'],['YQ','a'],['YQ==','a'],['Y*','InvalidCharacterError'],['','']])L('atob '+v,()=>{try{return atob(v)}catch(e){return e.name}},w);
L('removeChild',()=>{try{$('p').removeChild(document.body)}catch(e){return e.name+(e instanceof DOMException)}},'NotFoundErrortrue');
        L('areas',()=>document.querySelector('map').areas.length,1);
L('transfer',()=>{const t=new DataTransfer;t.items.add(new File(['a'],'b.txt',{type:'text/plain'}));t.items.add('q','text/plain');$('fi').files=t.files;return [$('fi').files.length,$('fi').files[0].name,t.items.length,t.items[0].kind,t.getData('text'),t.items[0].getAsFile().size]},[1,'b.txt',2,'file','q',1]);
        L('clear',()=>{const t=new DataTransfer;t.items.add(new File([''],'a'));t.items.clear();return [t.items.length,t.files.length]},[0,0]);
L('rect',()=>B('r'),[5,6,20,10]);
        L('circle',()=>B('c'),[40,40,20,20]);
        L('g',()=>B('g'),[-2,0,7,5]);
        L('path',()=>B('pa').slice(0,3),[0,0,10]);
        L('text',()=>B('t'),[0,22,20,10]);
        L('empty',()=>B('e'),[0,0,0,0]);
        L('svg',()=>{const b=B('s');return b.length},4);
        L('baseVal',()=>[$('s').width.baseVal.value,$('c').r.baseVal.value,$('r').x.baseVal.value],[200,10,5]);
        L('set baseVal',()=>{$('r').x.baseVal.value=9;return $('r').getAttribute('x')},'9');
        L('canvas system',()=>{$('p').style.color='Canvas';return $('p').style.color},'Canvas');

        console.log('done');</script>)HTML");
    EXPECT_EQ(p.console, "log:done\n");
}

// A <details> opened by a script says so, once, as a task; and a module may be written into its address.
TEST(Script, DetailsSaysItOpenedOnce) {
    Page p(R"HTML(<!DOCTYPE html><body><details id=de>x</details><script>
        const de = document.getElementById('de');
        de.addEventListener('toggle', (e) => console.log(e.oldState + '>' + e.newState, e instanceof ToggleEvent));
        de.open = true; de.open = false; de.open = true;
        import('data:text/javascript,export default 7').then((m) => console.log(m.default));
        console.log('first');</script>)HTML");
    EXPECT_TRUE(p.console.starts_with("log:first\n")) << p.console;
    p.script->tick();
    EXPECT_NE(p.console.find("log:7\n"), std::string::npos) << p.console;
    EXPECT_NE(p.console.find("log:closed>open true\n"), std::string::npos) << p.console;
    const std::string once = p.console;
    p.script->tick();
    EXPECT_EQ(p.console, once);
}

TEST(Interfaces, GettersAreOnThePrototypes) {
    Page p("<!DOCTYPE html><body><p id=a title=t>x</p><script>"
           "const has = (t, k) => !!Object.getOwnPropertyDescriptor(t.prototype, k)?.get;"
           "console.log(has(Request, 'url'), has(XMLHttpRequest, 'readyState'), has(Attr, 'ownerElement'), has(Document, 'doctype'),"
           "  has(HTMLCollection, 'length'), has(HTMLElement, 'dataset'), has(Navigator, 'languages'), typeof History.prototype.go);"
           "console.log(String(navigator), String(history), document.doctype.name, document.body.children.length);"
           "console.log(Object.getOwnPropertyDescriptor(window, 'document').get.call(window) === document, "
           "  Object.getOwnPropertyDescriptor(window, 'closed').get.call(window)); window.name = 'n';"
           "Object.defineProperty(window, 'navigator', {value: 5, configurable: true}); console.log(name, navigator, Object.getOwnPropertyDescriptor(window, 'navigator').value);"
           "try { new Navigator } catch (e) { console.log(e.name) }</script>");
    EXPECT_EQ(p.console, "log:true true true true true true true function\n"
                         "log:[object Navigator] [object History] html 2\nlog:true false\nlog:n 5 5\nlog:TypeError\n");
}

TEST(Interfaces, EachEventHasItsOwnType) {
    Page p("<body><p id=a>x</p><script>"
           "const e = new MouseEvent('click', {clientX: 5, bubbles: true});"
           "console.log(e instanceof UIEvent, e instanceof KeyboardEvent, e.clientX, e.clientY, e.ctrlKey, e.detail, e.view);"
           "class Mine extends Event { constructor() { super('mine'); this.detail = 7; } }"
           "console.log(new Mine().detail, new Mine() instanceof Mine, new CustomEvent('x').detail);"
           "a.addEventListener('click', e => console.log(e instanceof PointerEvent, e.returnValue, e.srcElement === a)); a.click();"
           "const c = document.createEvent('MouseEvents'); c.initMouseEvent('x', true, true, window, 1, 0, 0, 7, 8);"
           "console.log(c instanceof MouseEvent, c.type, c.clientX);</script>");
    EXPECT_EQ(p.console, "log:true false 5 0 false 0 null\nlog:7 true null\nlog:true true true\nlog:true x 7\n");
}

TEST(Interfaces, TablesRowsAndCells) {
    Page p("<body><table id=t><tr id=a><td>1<td id=c>2</table><script>"
           "const rows = t.rows, row = t.insertRow(0); row.insertCell().textContent = 'n';"
           "console.log(rows.length, row.rowIndex, a.rowIndex, c.cellIndex, c.colSpan, row.cells.length);"
           "while (rows.length) t.deleteRow(0);"
           "t.createTHead().insertRow(); t.createCaption();"
           "console.log(t.outerHTML); try { t.insertRow(9) } catch (e) { console.log(e.name) }</script>");
    EXPECT_EQ(p.console, "log:2 0 1 1 1 1\nlog:<table id=\"t\"><caption></caption><thead><tr></tr></thead><tbody></tbody></table>\nlog:IndexSizeError\n");
}

TEST(Interfaces, FieldsSelectionsAndNumbers) {
    Page p("<body><label id=l for=i>a</label><input id=i value=hello maxlength=9><input id=n type=number min=1 max=9 step=2 value=4>"
           "<button type=button id=go onclick='console.log(i.selectionStart); i.setSelectionRange(4, 4)'>g</button><script>"
           "i.setSelectionRange(1, 3); i.setRangeText('XY!'); console.log(i.value, i.selectionStart, i.selectionEnd);"
           "i.select(); console.log(i.selectionStart, i.selectionEnd, i.maxLength, i.labels[0] === l, l.control === i);"
           "n.stepUp(); const up = n.value; n.stepDown(9); console.log(up, n.value, n.valueAsNumber, n.selectionStart);</script>");
    EXPECT_EQ(p.console, "log:hXY!lo 1 4\nlog:0 6 9 true true\nlog:5 1 1 null\n");
    // A caret moved by a script is the field's own.
    p.forms.focused = p.byId("i");
    p.forms.anchor = p.forms.caret = 2;
    p.console.clear();
    p.script->click(p.byId("go"), 0, 0);
    EXPECT_EQ(p.console, "log:2\n");
    EXPECT_EQ(p.forms.caret, 4u);
}

TEST(Interfaces, WhatsSelectedInAField) {
    // "가" is three bytes and one unit, the emoji four and two.
    Page p("<body><textarea id=t>가나 bold \xF0\x9F\x98\x80!</textarea><input id=other value=x><button type=button id=go>B</button><script>"
           "const say = () => console.log(t.selectionStart, t.selectionEnd, t.selectionDirection);"
           "go.onclick = () => { say(); const a = t.selectionStart, b = t.selectionEnd, v = t.value;"
           "  t.value = v.slice(0, a) + '**' + v.slice(a, b) + '**' + v.slice(b); say(); t.setSelectionRange(a + 2, b + 2); say(); };"
           "other.onclick = () => { t.setSelectionRange(3, 7, 'backward'); say(); t.value = t.value; say(); t.setSelectionRange(8, 9); say(); };</script>");
    const Node* t = p.byId("t");
    const auto click = [&](const char* id) { p.console.clear(); p.script->click(p.byId(id), 0, 0); return p.console; };
    // Selected by the user, from its end back; the button takes the keyboard, and it's still known.
    p.forms.moveTo(t);
    p.forms.anchor = 11;
    p.forms.caret = 7;
    p.forms.moveTo(p.byId("go"));
    EXPECT_EQ(p.forms.caret, 0u);
    EXPECT_EQ(click("go"), "log:3 7 backward\nlog:15 15 none\nlog:5 9 none\n");
    EXPECT_EQ(p.forms.value(t), "가나 **bold** \xF0\x9F\x98\x80!");
    // What the script selected is what's selected when the field has the keyboard again.
    p.forms.moveTo(nullptr);
    p.forms.moveTo(t);
    EXPECT_EQ(p.forms.anchor, 9u);
    EXPECT_EQ(p.forms.caret, 13u);
    // With the keyboard: the ends the right way round, kept by the same value again.
    EXPECT_EQ(click("other"), "log:3 7 backward\nlog:3 7 backward\nlog:8 9 none\n");
    EXPECT_EQ(p.forms.anchor, 12u);
    EXPECT_EQ(p.forms.caret, 13u);
    // A field of its own: nothing of the other's. One never in has its end.
    p.forms.moveTo(p.byId("other"));
    EXPECT_EQ(p.forms.caret, 1u);
    EXPECT_EQ(p.forms.anchor, 1u);
    // Shorter since: inside it still.
    p.forms.setValue(t, "ab");
    p.forms.moveTo(t);
    EXPECT_EQ(p.forms.caret, 2u);
}

TEST(Interfaces, APageIsToldWhenTheSelectionChanges) {
    Page p("<body><textarea id=t>one two</textarea><input id=i value=abc><button type=button id=go>B</button><script>"
           "const say = (e) => console.log(e.type, e.target.id, e.target.selectionStart, e.target.selectionEnd);"
           "document.addEventListener('selectionchange', say); document.addEventListener('select', say);"
           "i.onselectionchange = () => { console.log('own'); i.setSelectionRange(1, 2); };"
           "go.onclick = () => { t.setSelectionRange(1, 2); t.setSelectionRange(4, 7); console.log('after'); };</script>");
    const auto told = [&] {
        for (int i = 0; i < 4; ++i) p.script->tick(true);
        return std::exchange(p.console, {});
    };
    EXPECT_EQ(told(), "");
    // By the user: told soon, once for what came together, and not again for the same.
    p.forms.moveTo(p.byId("t"));
    p.forms.anchor = 0;
    p.forms.caret = 2;
    p.script->selectionMoved();
    p.forms.caret = 3;
    p.script->selectionMoved();
    EXPECT_EQ(p.console, "");
    EXPECT_EQ(told(), "log:select t 0 3\nlog:selectionchange t 0 3\n");
    p.script->selectionMoved();
    EXPECT_EQ(told(), "");
    p.forms.anchor = 3;   // only the caret now
    p.script->selectionMoved();
    EXPECT_EQ(told(), "log:selectionchange t 3 3\n");
    // The keyboard gone and back, with what was selected: nothing's changed.
    p.forms.moveTo(nullptr);
    p.script->selectionMoved();
    p.forms.moveTo(p.byId("t"));
    p.script->selectionMoved();
    EXPECT_EQ(told(), "");
    // By a script: after it's done.
    p.script->click(p.byId("go"), 0, 0);
    EXPECT_EQ(told(), "log:after\nlog:select t 4 7\nlog:selectionchange t 4 7\n");
    // A page that selects the same each time it's told is told of that once.
    p.forms.moveTo(p.byId("i"));
    p.script->selectionMoved();
    EXPECT_EQ(told(), "log:own\nlog:selectionchange i 1 2\nlog:select i 1 2\nlog:own\nlog:selectionchange i 1 2\n");
}

TEST(Interfaces, WhereDrawnTextIsInItsNode) {
    // Spaces collapsed, one gone where a line ends, a soft hyphen drawn as one, capitals, an ellipsis.
    const std::string data = "  One\n  two exam\xC2\xADple \xEA\xB0\x80\xEB\x82\x98 end";
    const std::vector<std::string_view> runs{"ONE two", "exam-", "ple \xEA\xB0\x80", "\xEB\x82\x98\xE2\x80\xA6"};
    const auto from = [&](size_t run, size_t byte) { return placeInData(data, runs, run, byte); };
    EXPECT_EQ(from(0, 0), 2u);
    EXPECT_EQ(from(0, 4), 8u);                      // "two", after a line end and two spaces
    EXPECT_EQ(from(0, 7), 11u);
    EXPECT_EQ(from(1, 0), 12u);
    EXPECT_EQ(from(1, 5), 16u);                     // after the hyphen that isn't in it
    EXPECT_EQ(from(2, 0), 18u);
    EXPECT_EQ(from(2, 7), data.find("\xEB\x82\x98"));
    EXPECT_EQ(from(3, 6), data.find(" end"));       // after the ellipsis
    // And back: a beginning goes to what's drawn next, an end stays with what's drawn before.
    using Spot = std::pair<size_t, size_t>;
    EXPECT_EQ(placeInRuns(data, runs, 0, false), (Spot{0, 0}));
    EXPECT_EQ(placeInRuns(data, runs, 8, false), (Spot{0, 4}));
    EXPECT_EQ(placeInRuns(data, runs, 11, true), (Spot{0, 7}));
    EXPECT_EQ(placeInRuns(data, runs, 12, false), (Spot{1, 0}));
    EXPECT_EQ(placeInRuns(data, runs, data.size(), true), (Spot{3, 3}));
    EXPECT_EQ(placeInRuns(data, {}, 3, false), (Spot{0, 0}));
    // Zero width spaces and soft hyphens before a space.
    const std::string unseen = "a\xE2\x80\x8B b\xC2\xAD c";
    EXPECT_EQ(placeInData(unseen, {"a b c"}, 0, 2), 5u);
    EXPECT_EQ(placeInData(unseen, {"a b c"}, 0, 4), 9u);
}

TEST(Interfaces, TextSelectedOnThePage) {
    Page p("<body><p id=a>One <b id=b>two</b> three</p><p id=c>Four</p><template></template><script>"
           "const s = getSelection(), show = () => console.log(s.type, s.rangeCount, JSON.stringify(String(s)), s.anchorNode?.data, s.anchorOffset, s.focusNode?.data, s.focusOffset, s.direction);"
           "const run = (f) => { try { f(); show(); } catch (e) { console.log(e.name); } };"
           "document.addEventListener('selectionchange', (e) => { console.log('told', e.target === document); show(); });"
           "b.onclick = () => { const r = s.getRangeAt(0), d = document.createElement('div'); d.append(r.cloneContents());"
           "  console.log(d.innerHTML, '|', String(r), s.containsNode(b), s.containsNode(a), s.containsNode(a, true), r.compareBoundaryPoints(Range.START_TO_END, r)); };"
           "c.onclick = () => { run(() => s.selectAllChildren(a)); run(() => s.collapseToEnd()); run(() => s.extend(c.firstChild, 2));"
           "  run(() => s.setBaseAndExtent(c.firstChild, 3, b.firstChild, 1)); run(() => s.collapse(b.firstChild, 9)); const r = s.getRangeAt(0); s.removeAllRanges();"
           "  run(() => s.addRange(r)); console.log(s.getRangeAt(0) === r); run(() => s.removeRange(r)); run(() => s.getRangeAt(0)); };</script>");
    using Selected = PageScript::Host::PageSelection;
    const auto told = [&] {
        for (int i = 0; i < 3; ++i) p.script->tick(true);
        return std::exchange(p.console, {});
    };
    EXPECT_EQ(told(), "");
    const Node* one = p.byId("a")->children[0];
    const Node* three = p.byId("a")->children[2];
    p.selected = Selected{one, 2, three, 3, "e two th"};
    p.script->pageSelectionMoved();
    p.script->pageSelectionMoved();
    EXPECT_EQ(told(), "log:told true\nlog:Range 1 \"e two th\" One  2  three 3 forward\n");
    p.script->pageSelectionMoved();
    EXPECT_EQ(told(), "");
    p.script->click(p.byId("b"), 0, 0);
    EXPECT_EQ(told(), "log:e <b id=\"b\">two</b> th | e two th true false true 1\n");
    // Gone, as when the page is pressed.
    p.selected.reset();
    p.script->pageSelectionMoved();
    EXPECT_EQ(told(), "log:told true\nlog:None 0 \"\" undefined 0 undefined 0 none\n");
    // By a script: selected on the page too, the way it said.
    p.script->click(p.byId("c"), 0, 0);
    EXPECT_EQ(p.console,
              "log:Range 1 \"as drawn\" undefined 0 undefined 3 forward\n"
              "log:Caret 1 \"\" undefined 3 undefined 3 none\n"
              "log:Range 1 \"as drawn\" undefined 3 Four 2 forward\n"
              "log:Range 1 \"as drawn\" Four 3 two 1 backward\n"
              "log:IndexSizeError\n"
              "log:Range 1 \"as drawn\" two 1 Four 3 forward\n"
              "log:true\n"
              "log:None 0 \"\" undefined 0 undefined 0 none\n"
              "log:IndexSizeError\n");
    EXPECT_FALSE(p.selected);
}

// A caret a script puts in an editable box is put there on the page too; one elsewhere isn't.
TEST(Interfaces, ACaretInAnEditableBox) {
    Page p("<body><p id=out>out</p><div id=box contenteditable>one<b id=b>two</b><i id=not contenteditable=false>x</i></div><script>const s = getSelection(), $ = (id) => document.getElementById(id);"
           "console.log($('box').isContentEditable, $('b').isContentEditable, $('not').isContentEditable, $('out').isContentEditable);"
           "$('out').onclick = () => { s.collapse($('out').firstChild, 1); console.log(s.type); };"
           "$('b').onclick = (e) => { e.stopPropagation(); s.collapse($('b').firstChild, 2); console.log(s.type, s.anchorOffset); };"
           "$('box').onclick = () => { s.collapse($('box'), 2); console.log(s.type, s.anchorNode.id, s.anchorOffset); };</script>");
    EXPECT_EQ(p.console, "log:true true false false\n");
    p.script->click(p.byId("out"), 0, 0);
    EXPECT_FALSE(p.selected);
    const Node* two = p.byId("b")->children[0];
    p.script->click(p.byId("b"), 0, 0);
    ASSERT_TRUE(p.selected);
    EXPECT_TRUE(p.selected->anchor == two && p.selected->focus == two && p.selected->anchor_at == 2 && p.selected->focus_at == 2);
    p.script->click(p.byId("box"), 0, 0);            // (before what's in it third: at the start of its text)
    ASSERT_TRUE(p.selected);
    EXPECT_TRUE(p.selected->anchor == p.selected->focus && p.selected->anchor == p.byId("not")->children[0] && p.selected->anchor_at == 0);
    EXPECT_EQ(p.console, "log:true true false false\nlog:Caret\nlog:Caret 2\nlog:Caret box 2\n");
}

// What's written in an editable box, each from a start with its caret (|) or what's selected ([ ]) to
// what's in it after; ~ is a space that doesn't collapse.
TEST(Interfaces, WritingInAnEditableBox) {
    const auto after = [](const std::string& html, const std::vector<std::pair<std::string, std::string>>& steps, const std::string& how = "contenteditable") {
        Page p("<body><div id=box " + how + ">" + html + "</div><script>const s = getSelection(), box = document.getElementById('box'), at = [];"
               "const walk = (n) => { for (const c of [...n.childNodes]) { if (c.nodeType !== 3) { walk(c); continue; }"
               "  for (let i; (i = c.data.search(/[|\\[\\]]/)) >= 0;) { c.data = c.data.slice(0, i) + c.data.slice(i + 1); at.push([c, i]); }"
               "  if (!c.data) { const up = c.parentNode, i = [...up.childNodes].indexOf(c); for (const a of at) if (a[0] === c) { a[0] = up; a[1] = i; } c.remove(); } } };"
               "walk(box); if (at.length) s.setBaseAndExtent(...at[0], ...at[at.length - 1]);"
               "document.body.onclick = () => { const p = [s.focusNode, s.focusOffset], m = document.createTextNode('|');"
               "  if (p[0].nodeType === 3) p[0].data = p[0].data.slice(0, p[1]) + '|' + p[0].data.slice(p[1]); else p[0].insertBefore(m, p[0].childNodes[p[1]] || null);"
               "  console.log(box.innerHTML.replace(/&nbsp;/g, '~') + (s.isCollapsed ? '' : ' (selected)')); };</script>");
        for (const auto& [type, data] : steps) (void)p.script->edit(p.byId("box"), type, data);
        p.console.clear();
        p.script->click(p.byId("box")->parent, 0, 0);
        return p.console.size() > 5 ? p.console.substr(4, p.console.size() - 5) : p.console;
    };
    const auto typed = [&](const std::string& html, const std::string& text) { return after(html, {{"insertText", text}}); };
    const auto does = [&](const std::string& html, const std::string& type) { return after(html, {{type, ""}}); };
    EXPECT_EQ(typed("ab|c", "X"), "abX|c");
    EXPECT_EQ(typed("a<b>b|</b>c", "X"), "a<b>bX|</b>c");
    EXPECT_EQ(typed("a[b<i>c</i>d]e", "X"), "aX|e");
    EXPECT_EQ(typed("<div>|<br></div>", "X"), "<div>X|</div>");
    EXPECT_EQ(after("", {{"insertText", "X"}, {"insertText", "Y"}}), "XY|");
    // Spaces that would collapse don't; between two words it's a plain one.
    EXPECT_EQ(typed("ab|", " "), "ab~|");
    EXPECT_EQ(after("ab|", {{"insertText", " "}, {"insertText", "c"}}), "ab c|");
    EXPECT_EQ(after("ab|c", {{"insertText", " "}, {"insertText", " "}}), "ab ~|c");
    // Enter: a block of its own for what's after.
    EXPECT_EQ(does("<p>ab|cd</p>", "insertParagraph"), "<p>ab</p><p>|cd</p>");
    EXPECT_EQ(does("<p>ab|</p>", "insertParagraph"), "<p>ab</p><p>|<br></p>");
    EXPECT_EQ(does("<p>|ab</p>", "insertParagraph"), "<p><br></p><p>|ab</p>");
    EXPECT_EQ(does("<p>a<b>b|c</b>d</p><p>e</p>", "insertParagraph"), "<p>a<b>b</b></p><p><b>|c</b>d</p><p>e</p>");
    EXPECT_EQ(does("ab|cd", "insertParagraph"), "ab<div>|cd</div>");
    EXPECT_EQ(does("ab|", "insertParagraph"), "ab<div>|<br></div>");
    EXPECT_EQ(does("<h1>ab|</h1>", "insertParagraph"), "<h1>ab</h1><div>|<br></div>");
    EXPECT_EQ(does("<ul><li>ab|</li></ul>", "insertParagraph"), "<ul><li>ab</li><li>|<br></li></ul>");
    EXPECT_EQ(does("<ul><li>ab</li><li>|<br></li></ul>", "insertParagraph"), "<ul><li>ab</li></ul><div>|<br></div>");
    EXPECT_EQ(does("<p>ab|cd</p>", "insertLineBreak"), "<p>ab<br>|cd</p>");
    EXPECT_EQ(does("<p>ab|</p>", "insertLineBreak"), "<p>ab<br>|<br></p>");
    EXPECT_EQ(after("<p>ab|</p>", {{"insertParagraph", ""}, {"insertText", "c"}, {"insertParagraph", ""}, {"insertText", "d"}}), "<p>ab</p><p>c</p><p>d|</p>");
    // Backspace and Delete: a character as it's seen, and where two blocks meet, one of them.
    EXPECT_EQ(does("ab|c", "deleteContentBackward"), "a|c");
    EXPECT_EQ(does("a\xED\x95\x9C|c", "deleteContentBackward"), "a|c");
    EXPECT_EQ(does("a\xF0\x9F\x98\x80|", "deleteContentBackward"), "a|");
    EXPECT_EQ(does("ab|c", "deleteContentForward"), "ab|");
    EXPECT_EQ(does("a<b>b</b>|c", "deleteContentBackward"), "a|c");
    EXPECT_EQ(does("<p>ab</p><p>|cd</p>", "deleteContentBackward"), "<p>ab|cd</p>");
    EXPECT_EQ(does("<p>ab</p>\n<p>|cd</p>", "deleteContentBackward"), "<p>ab|cd</p>");
    EXPECT_EQ(does("<p>ab|</p><p>cd</p>", "deleteContentForward"), "<p>ab|cd</p>");
    EXPECT_EQ(does("<p>ab</p><p>|<br></p>", "deleteContentBackward"), "<p>ab|</p>");
    EXPECT_EQ(does("<p><br></p><p>|cd</p>", "deleteContentBackward"), "<p>|cd</p>");
    EXPECT_EQ(does("ab<div>|cd</div>", "deleteContentBackward"), "ab|cd");
    EXPECT_EQ(does("<p>|ab</p>", "deleteContentBackward"), "<p>|ab</p>");
    EXPECT_EQ(does("<p>a|</p>", "deleteContentBackward"), "<p>|<br></p>");
    EXPECT_EQ(does("<p>a[b</p><p>c</p><p>d]e</p>", "deleteContentBackward"), "<p>a|e</p>");
    EXPECT_EQ(does("<p>[ab</p><p>cd]</p>", "deleteByCut"), "<p>|<br></p>");
    EXPECT_EQ(does("[ab]<div>c</div>", "deleteByCut"), "|<br><div>c</div>");
    EXPECT_EQ(does("a<br>[b]", "deleteByCut"), "a<br>|<br>");
    // Pasted: a line's a line; where it's plain text, by line breaks.
    EXPECT_EQ(after("<p>a|b</p>", {{"insertFromPaste", "x\ny"}}), "<p>ax</p><p>y|b</p>");
    EXPECT_EQ(after("a|b", {{"insertFromPaste", "x\r\ny"}}, "contenteditable=plaintext-only"), "ax<br>y|b");
    // Undone in steps: what's typed on end is one.
    EXPECT_EQ(after("ab|", {{"insertText", "c"}, {"insertText", "d"}, {"historyUndo", ""}}), "ab|");
    EXPECT_EQ(after("<p>ab|</p>", {{"insertText", "c"}, {"insertParagraph", ""}, {"insertText", "d"}, {"historyUndo", ""}, {"historyUndo", ""}}), "<p>abc|</p>");
    EXPECT_EQ(after("ab|", {{"insertText", "c"}, {"historyUndo", ""}, {"historyRedo", ""}}), "abc|");
    EXPECT_EQ(after("ab|", {{"historyUndo", ""}}), "ab|");
}

// What's in a blank frame's document is that document's, and its editing commands are for what's in it.
TEST(Interfaces, ABlankFramesDocumentOwnsWhatsInIt) {
    Page p("<body><p id=a>x</p><iframe id=f></iframe><script>const d = f.contentDocument; d.body.innerHTML = '<div>one</div>';"
           "const t = d.body.firstChild.firstChild, e = document.createElement('i');"
           "console.log(t.ownerDocument === d, d.body.ownerDocument === d, a.ownerDocument === document, e.ownerDocument === document, d.ownerDocument);"
           "d.body.append(e); console.log(e.ownerDocument === d, d.designMode, d.body.isContentEditable); d.designMode = 'on'; console.log(d.designMode, d.body.isContentEditable);"
           "d.getSelection().collapse(t, 3); console.log(d.execCommand('insertText', false, 'X'), document.execCommand('insertText', false, 'Y'), d.body.innerHTML);</script>");
    EXPECT_EQ(p.console, "log:true true true true null\nlog:true off false\nlog:on true\nlog:true false <div>oneX</div><i></i>\n");
}

// An editor's bar: document.execCommand on what's selected ([ ]) or at the caret (|); what's selected after, too.
TEST(Interfaces, AnEditorsBar) {
    const auto does = [](const std::string& html, const std::string& commands) {
        Page p("<body><div id=box contenteditable>" + html + "</div><script>const s = getSelection(), box = document.getElementById('box'), at = [];"
               "const walk = (n) => { for (const c of [...n.childNodes]) { if (c.nodeType !== 3) { walk(c); continue; }"
               "  for (let i; (i = c.data.search(/[|\\[\\]]/)) >= 0;) { c.data = c.data.slice(0, i) + c.data.slice(i + 1); at.push([c, i]); }"
               "  if (!c.data) { const up = c.parentNode, i = [...up.childNodes].indexOf(c); for (const a of at) if (a[0] === c) { a[0] = up; a[1] = i; } c.remove(); } } };"
               "walk(box); s.setBaseAndExtent(...at[0], ...at[at.length - 1]);"
               "const x = (c, v) => document.execCommand(c, false, v), is = (c) => document.queryCommandState(c);"
               "const said = []; for (const r of [" + commands + "]) if (typeof r === 'string') said.push(r);"
               "console.log(box.innerHTML.replace(/&nbsp;/g, '~') + (s.isCollapsed ? '' : ' ' + s.getRangeAt(0).toString()) + (said.length ? ' ' + said.join() : ''));</script>");
        return p.console.size() > 5 ? p.console.substr(4, p.console.size() - 5) : p.console;
    };
    EXPECT_EQ(does("a[bc]d", "x('bold')"), "a<b>bc</b>d bc");
    EXPECT_EQ(does("a[bc]d", "x('bold'), String(is('bold')), x('bold'), String(is('bold'))"), "abcd bc true,false");
    EXPECT_EQ(does("<b>a[b]c</b>", "x('bold')"), "<b>a</b>b<b>c</b> b");
    EXPECT_EQ(does("<b>a<i>x[b]y</i>c</b>", "x('bold')"), "<b>a<i>x</i></b><i>b</i><b><i>y</i>c</b> b");
    EXPECT_EQ(does("<p>a[b</p><p>c]d</p>", "x('italic')"), "<p>a<i>b</i></p><p><i>c</i>d</p> bc");
    EXPECT_EQ(does("<b>a</b>[b]", "x('bold')"), "<b>ab</b> b");
    EXPECT_EQ(does("a|b", "x('bold'), String(is('bold')), x('insertText', 'X'), x('insertText', 'Y')"), "a<b>XY</b>b true");
    EXPECT_EQ(does("a[b]c", "x('createLink', '/x')"), "a<a href=\"/x\">b</a>c b");
    EXPECT_EQ(does("a<a href=\"/x\">b|c</a>", "x('unlink')"), "abc");
    EXPECT_EQ(does("a[b]c", "x('foreColor', 'red')"), "a<span style=\"color: red;\">b</span>c b");
    EXPECT_EQ(does("<p>[a</p><p>b]</p><p>c</p>", "x('insertUnorderedList'), String(is('insertUnorderedList'))"), "<ul><li>a</li><li>b</li></ul><p>c</p> ab true");
    EXPECT_EQ(does("<ul><li>a</li><li>b|</li><li>c</li></ul>", "x('insertUnorderedList')"), "<ul><li>a</li></ul><div>b</div><ul><li>c</li></ul>");
    EXPECT_EQ(does("<ul><li>a|</li></ul>", "x('insertOrderedList')"), "<ol><li>a</li></ol>");
    EXPECT_EQ(does("ab|<div>c</div>", "x('insertOrderedList')"), "<ol><li>ab</li></ol><div>c</div>");
    EXPECT_EQ(does("<p>a|</p>", "x('formatBlock', '<h2>'), document.queryCommandValue('formatBlock')"), "<h2>a</h2> h2");
    EXPECT_EQ(does("<p>a|</p>", "x('justifyCenter')"), "<p style=\"text-align: center;\">a</p>");
    EXPECT_EQ(does("<p>a|d</p>", "x('insertHTML', 'b<i>c</i>')"), "<p>ab<i>c</i>d</p>");
    EXPECT_EQ(does("<p>a|d</p>", "x('insertHTML', '<p>b</p><p>c</p>')"), "<p>a</p><p>b</p><p>c</p><p>d</p>");
    EXPECT_EQ(does("a[bc]d", "x('bold'), x('undo')"), "abcd bc");
    // Sizes, and one colour after another: one element.
    EXPECT_EQ(does("a[b]c", "x('fontSize', '5'), document.queryCommandValue('fontSize')"), "a<font size=\"5\">b</font>c b 5");
    EXPECT_EQ(does("a[b]c", "x('fontSize', '5'), x('fontSize', '2'), x('foreColor', 'red'), x('foreColor', 'blue'), String(x('fontSize', '9'))"),
              "a<font size=\"2\"><span style=\"color: blue;\">b</span></font>c b false");
    // Further in, and out.
    const std::string in = "<blockquote style=\"margin: 0 0 0 40px; border: none; padding: 0px;\">";
    EXPECT_EQ(does("<p>[a</p><p>b]</p><p>c</p>", "x('indent')"), in + "<p>a</p><p>b</p></blockquote><p>c</p> ab");
    EXPECT_EQ(does("<p>[a</p><p>b]</p><p>c</p>", "x('indent'), x('outdent')"), "<p>a</p><p>b</p><p>c</p> ab");
    EXPECT_EQ(does("a|", "x('indent'), x('indent'), x('outdent')"), in + "<div>a</div></blockquote>");
    EXPECT_EQ(does("<p>a|</p>", "String(x('outdent'))"), "<p>a</p> false");
    EXPECT_EQ(does("<ul><li>a</li><li>[b</li><li>c]</li><li>d</li></ul>", "x('indent')"), "<ul><li>a<ul><li>b</li><li>c</li></ul></li><li>d</li></ul> bc");
    EXPECT_EQ(does("<ul><li>a<ul><li>b|</li><li>c</li></ul></li><li>d</li></ul>", "x('outdent')"), "<ul><li>a</li><li>b<ul><li>c</li></ul></li><li>d</li></ul>");
    EXPECT_EQ(does("<ul><li>a</li><li>b|</li></ul>", "x('outdent')"), "<ul><li>a</li></ul><div>b</div>");
    EXPECT_EQ(does("<ul><li>a</li><li>b|</li></ul>", "x('indent'), x('undo')"), "<ul><li>a</li><li>b</li></ul>");
    EXPECT_EQ(does("a[bc]d", "String(x('copy')), String(document.queryCommandSupported('copy')), String(document.queryCommandSupported('bold')), String(x('nothing'))"), "abcd bc true,true,true,false");
}

// Fields and forms by their names, as older pages say it; and lists of options written to.
TEST(Interfaces, FieldsByName) {
    Page p(R"(<body><form name=login id=f><input name=user value=kim><input name=sort value=x><input type=radio name=r value=1><input type=radio name=r value=2 checked>
        <input name=action value=q><select name=s><option value=a>A<option value=b>B</select><button name=go value=y>Go</button></form><img name=pic><script>
        const f = document.login, s = f.s, out = (...a) => console.log(a.map(String).join('|'));
        out(f === document.forms.login, f === document.forms['f'], f.user.value, f.elements.user.value, f.elements.sort.value, f[0].name, typeof f.action, typeof f.none, 'user' in f.elements, document.pic === document.images.pic);
        f.user.value = 'lee'; out(f.elements['user'].value, f.r.length, f.r.value, f.r instanceof RadioNodeList, [...f].length, f.elements.namedItem('r').value); f.r.value = '1'; out(f.elements.r.value, f.r[0].checked);
        out(f instanceof HTMLFormElement, f instanceof HTMLElement, f.nodeType, document.nodeType, document.nosuch, new FormData(f, f.go).get('go'), new FormData(f).has('go'));
        const o = s.options; o.length = 0; out(o.length, s.innerHTML, o === s.options);
        for (const [t, v] of [['one', 1], ['two', 2]]) s.options[s.options.length] = new Option(t, v, false, v === 2);
        out(o.length, s.value, s[0].text, s.selectedIndex, o.selectedIndex); o.add(new Option('zero', 0), 0); out(o.length, o[0].text, s.value); o[1] = null; o.remove(0); out(o.length, o[0].value); s.length = 3; out(s.innerHTML);
    </script>)");
    EXPECT_EQ(p.console,
              "log:true|true|kim|kim|x|user|string|undefined|true|true\nlog:lee|2|2|true|7|2\nlog:1|true\nlog:true|true|1|9|undefined|y|false\nlog:0||true\n"
              "log:2|2|one|1|1\nlog:3|zero|2\nlog:1|2\nlog:<option value=\"2\" selected=\"\">two</option><option></option><option></option>\n");
}

// What a control's state is to a selector, and what's wrong with it.
TEST(Interfaces, FormStates) {
    Page p(R"(<body><form id=f><input id=a required><input id=b type=email value=x><input id=c type=number min=1 max=5 step=2 value=4><input id=d type=date min=2026-02-01 value=2026-01-01>
        <input id=e readonly value=1><fieldset disabled><legend><input id=l></legend><input id=g required></fieldset><input id=h type=checkbox required checked></form><script>
        const ids = (q) => Array.from(document.querySelectorAll('input' + q), (e) => e.id).join(''), $ = (i) => document.getElementById(i);
        console.log([':invalid', ':valid', ':required', ':optional', ':disabled', ':enabled', ':read-only', ':in-range', ':out-of-range'].map(ids).join('|'), document.querySelectorAll('form:invalid').length);
        $('a').value = 'k'; $('b').value = 'a@b.kr'; $('c').value = '9'; console.log(ids(':invalid'), ids(':out-of-range'), $('c').validity.rangeOverflow, $('d').validity.rangeUnderflow);
        $('c').value = '4'; console.log($('c').validity.stepMismatch, $('g').willValidate, $('f').checkValidity());
    </script>)");
    EXPECT_EQ(p.console, "log:abcd|lh|agh|bcdel|g|abcdelh|egh|c| 1\nlog:cd c true true\nlog:true false false\n");
}

// Sorting as people do, dates from one to another, names of countries, lines' lengths, a form's list.
TEST(Interfaces, SortingRangesAndLines) {
    Page p(R"(<body><form id=f><fieldset name=fs><input name=a value=1></fieldset><output name=o>7</output><select name=m multiple><option selected>x<option>y<option selected>z</select><input type=image name=i></form>
        <input id=cv value=x><svg><path id=p d="M0 0H30V40"/><circle id=c r=10 /><rect id=r width=30 height=20 /><polyline id=l points="0,0 3,4"/><path id=e /></svg><div id=d><p>1</p><p>2</p></div><script>
        const $ = (i) => document.getElementById(i), out = (...a) => console.log(a.map(String).join('|')), by = (l, ...a) => l.sort(new Intl.Collator(...a).compare).join(' ');
        out(['resume', 'résumé', 'Resume', 'zebra', 'Äpfel', 'Apfel', 're\u0301sume\u0301'].sort((a, b) => a.localeCompare(b)).map((x) => x.normalize()).join(' '));
        out(by(['b', '가', 'a', '나', 'A', '3', '家'], 'ko'), ['b', '가', 'a'].sort((a, b) => a.localeCompare(b, 'ko')).join(''), by(['b', '가', 'a'], 'en'));
        out(by(['a10b', 'a2', 'a010a', 'a1'], undefined, { numeric: true }), new Intl.Collator('en', { sensitivity: 'base' }).compare('é', 'E'), new Intl.Collator('en', { sensitivity: 'accent' }).compare('é', 'E'),
            new Intl.Collator('en', { sensitivity: 'case' }).compare('é', 'e'), 'a'.localeCompare('B', undefined, { sensitivity: 'base' }));
        const d = (m, day, h = 0) => new Date(Date.UTC(2026, m, day, h)), F = (l, o) => new Intl.DateTimeFormat(l, { timeZone: 'UTC', ...o }), md = { month: 'short', day: 'numeric', year: 'numeric' };
        out(F('en', md).formatRange(d(0, 3), d(0, 7)), F('en', md).formatRange(d(0, 3), d(1, 2)), F('en', md).formatRange(d(0, 3), d(12, 2)), F('en', md).formatRange(d(0, 3), d(0, 3, 5)), F('en').formatRange(d(0, 3), d(0, 7)));
        out(F('en', { hour: 'numeric', minute: '2-digit' }).formatRange(d(0, 3, 13), d(0, 3, 15)), F('en', { hour: 'numeric', minute: '2-digit' }).formatRange(d(0, 3, 10), d(0, 3, 15)), F('ko', { year: 'numeric', month: 'long', day: 'numeric' }).formatRange(d(0, 3), d(0, 7)));
        out(new Intl.NumberFormat('en', { style: 'currency', currency: 'USD' }).formatRange(3, 5), new Intl.NumberFormat('en').formatRange(3, 5), new Intl.NumberFormat('ko').formatRange(3, 5));
        const N = (l, type) => new Intl.DisplayNames(l, { type }); out(N('ko', 'region').of('KR'), N('en', 'region').of('kr'), N('ko', 'language').of('en-CA'), N(['ko-KR'], 'currency').of('USD'), N('en', 'region').of('XX'));
        out($('p').getTotalLength(), $('p').getPointAtLength(35).y, $('p').getPointAtLength(999).y, Math.abs($('c').getTotalLength() - 20 * Math.PI) < 0.1, $('r').getTotalLength(), $('l').getTotalLength(), $('e').getTotalLength());
        out([...$('f').elements].map((e) => e.localName).join(), $('f').length, [...new FormData($('f'))].join(' '), $('f').checkValidity());
        $('cv').setCustomValidity('no'); const a = $('cv').matches(':invalid'); $('cv').setCustomValidity(''); out(a, $('cv').matches(':invalid'), document.querySelectorAll('input:invalid').length);
        try { localStorage.setItem('big', 'x'.repeat(6 << 20)); } catch (e) { out(e.name, e.code, e instanceof DOMException); }
        $('d').moveBefore($('d').children[1], $('d').children[0]); out($('d').getHTML()); $('d').setHTMLUnsafe('<b>q</b>'); out($('d').innerHTML);
    </script></body>)");
    EXPECT_EQ(p.console,
              "log:Apfel Äpfel resume Resume résumé résumé zebra\n"
              "log:3 가 나 家 a A b|가ab|a b 가\n"
              "log:a1 a2 a010a a10b|0|1|0|-1\n"
              "log:Jan 3 – 7, 2026|Jan 3 – Feb 2, 2026|Jan 3, 2026 – Jan 2, 2027|Jan 3, 2026|1/3/2026 – 1/7/2026\n"
              "log:1:00 – 3:00 PM|10:00 AM – 3:00 PM|2026년 1월 3일~7일\n"
              "log:$3.00 – $5.00|3–5|3~5\n"
              "log:대한민국|South Korea|영어(캐나다)|미국 달러|XX\n"
              "log:70|5|40|true|100|5|0\n"
              "log:fieldset,input,output,select|4|a,1 m,x m,z|true\n"
              "log:true|false|0\n"
              "log:QuotaExceededError|22|true\n"
              "log:<p>2</p><p>1</p>\n"
              "log:<b>q</b>\n");
}

// A <style>'s own rules and those a script puts in are one list; what's written to a rule is in the sheet.
TEST(Script, RulesChangedThroughTheirSheet) {
    Page p(R"(<head><style id=s>a { color: red } @media (min-width: 1px) { b { color: blue } i{} } u{}</style></head><body><script>
        const el = document.getElementById('s'), s = el.sheet, out = (...a) => console.log(a.map(String).join('|')), all = (x) => [...x.cssRules].map((r) => r.cssText.replace(/\s+/g, ' ')).join(' ');
        const u = s.cssRules[2];
        out(s.insertRule('p{}', s.cssRules.length), s.cssRules.length, s.cssRules[2] === u, s.insertRule('q{}'), s.cssRules[0].cssText, el.textContent.startsWith('a {'));
        s.deleteRule(0); out(all(s));
        const a = s.cssRules[0], m = s.cssRules[1];
        a.style.color = 'green'; a.style.setProperty('margin-top', '2px'); out(a.cssText, s.cssRules[0] === a, a.style.color, a.parentStyleSheet === s, a.parentRule);
        a.selectorText = '.z'; out(a.selectorText, a.cssText);
        m.cssRules[0].style.color = 'black'; m.deleteRule(1); m.insertRule('em{}', 1); out(m.cssText, m.cssRules[0].parentRule === m, m.cssRules[0].parentStyleSheet === s);
        try { s.deleteRule(9); } catch (e) { out(e.name, e.code, s.cssRules.length); }
        el.textContent = 'b{}'; a.style.color = 'red'; out(all(s));
        const c = new CSSStyleSheet(); c.replaceSync('x{} y{}'); c.insertRule('w{}'); c.deleteRule(1); c.cssRules[1].style.top = '1px'; out(all(c));
    </script></body>)");
    EXPECT_EQ(p.console,
              "log:3|4|true|0|q{}|true\n"
              "log:a { color: red } @media (min-width: 1px) { b { color: blue } i{} } u{} p{}\n"
              "log:a { color: green; margin-top: 2px; }|true|green|true|null\n"
              "log:.z|.z { color: green; margin-top: 2px; }\n"
              "log:@media (min-width: 1px) { b { color: black; } em{} }|true|true\n"
              "log:IndexSizeError|1|4\n"
              "log:b{}\n"
              "log:w{} y { top: 1px; }\n");
    EXPECT_FALSE(p.byId("s")->own_rules);
}

// :invalid says what the page's script is told: patterns, lengths, dates, several addresses.
TEST(Interfaces, WrongFieldsLookWrong) {
    Page p(R"(<body><input id=a pattern="[0-9]{3}-[0-9]{4}" value=123-4567><input id=b pattern="[0-9]{3}" value=1234><input id=c pattern="[가-힣]+" value=서울><input id=d pattern="(" value=x>
        <input id=e minlength=3 value=ab><input id=f minlength=2 value=가나><input id=g type=date min=2026-01-05 value=2026-01-04><input id=h type=time max=18:00 value=09:30>
        <input id=i type=email multiple value="a@b, c@d"><input id=j type=email multiple value="a@b, c"><input id=k pattern="(a+)+b" value=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaac><input id=l type=number pattern=x value=5><input id=m pattern=x value=""><script>
        const all = [...document.querySelectorAll('input')], on = (f) => all.filter(f).map((e) => e.id).join('');
        console.log(on((e) => e.matches(':invalid')), on((e) => e.id !== 'k' && !e.validity.valid)); document.getElementById('b').value = '123'; console.log(on((e) => e.matches(':invalid')));
    </script></body>)");
    EXPECT_EQ(p.console, "log:begj begj\nlog:egj\n");
}

// What's to wait till the page is idle goes after what's due, however early it was asked for;
// by its timeout however busy the page is; not once it's taken back.
TEST(Interfaces, IdleWorkWaitsItsTurn) {
    Page p(R"(<body><script>
        const say = (s) => () => console.log(s), spin = (ms) => { const end = performance.now() + ms; while (performance.now() < end); };
        requestIdleCallback((d) => { console.log('idle ' + d.didTimeout + ' ' + (d.timeRemaining() > 0 && d.timeRemaining() <= 50)); });
        cancelIdleCallback(requestIdleCallback(say('never')));
        scheduler.postTask(say('background'), { priority: 'background' });
        scheduler.postTask(say('visible'));
        let turns = 0;
        const busy = () => { spin(10); if (++turns < 6) setTimeout(busy, 0); else console.log('done'); };
        busy();
    </script></body>)");
    for (int i = 0; i < 400 && p.script->busy(); ++i) { p.script->tick(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    EXPECT_EQ(p.console, "log:visible\nlog:done\nlog:idle false true\nlog:background\n");
    Page q(R"(<body><script>
        let on = true;
        requestIdleCallback((d) => { on = false; console.log(d.didTimeout, d.timeRemaining(), performance.now() - t0 >= 40); }, { timeout: 40 });
        const t0 = performance.now(), busy = () => { const end = performance.now() + 10; while (performance.now() < end); if (on) setTimeout(busy, 0); };
        busy();
    </script></body>)");
    for (int i = 0; i < 400 && q.script->busy(); ++i) q.script->tick();
    EXPECT_EQ(q.console, "log:true 0 true\n");
}

TEST(Interfaces, PermissionsRoomAndTasks) {
    Page p(R"(<body><script>(async () => {
        const ask = async (n) => { try { const s = await navigator.permissions.query({ name: n }); return s.name + '=' + s.state; } catch (e) { return e.name; } };
        console.log(await ask('geolocation'), await ask('clipboard-write'), await ask('nothing'), (await navigator.storage.estimate()).quota > 1e6, await navigator.storage.persist());
        const l = [], stop = new AbortController(), post = (n, o) => scheduler.postTask(() => { l.push(n); return n; }, o);
        const all = [post('later', { priority: 'background' }), post('some'), post('first', { priority: 'user-blocking' }), post('never', { signal: stop.signal }).catch((e) => l.push(e.name))]; stop.abort();
        all.push(scheduler.postTask(async () => { l.push('a'); await scheduler.yield(); l.push('b'); }), post('c'));
        console.log((await Promise.all(all))[2], l.join()); console.log(await scheduler.postTask(() => { throw new RangeError('x'); }).catch((e) => e.name), await post('late', { delay: 5 }));
    })();</script></body>)");
    for (int i = 0; i < 300 && p.console.find("RangeError") == std::string::npos; ++i) {
        p.script->tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_EQ(p.console, "log:geolocation=denied clipboard-write=granted TypeError true false\nlog:first AbortError,first,some,a,b,c,later\nlog:RangeError late\n");
}

TEST(Interfaces, WhatEveryBrowserHas) {
    Page p(R"(<body><p id=t part="a b">text</p><button id=b popovertarget=pop>x</button><div id=pop popover></div><dialog id=d>q</dialog><script>
        const $ = (i) => document.getElementById(i), out = (...a) => console.log(a.map((x) => typeof x === 'string' ? x : JSON.stringify(x)).join(' ')), why = (f) => { try { return f(); } catch (e) { return e.name; } };
        const t = $('t').firstChild, r = new StaticRange({ startContainer: t, startOffset: 1, endContainer: t, endOffset: 3 }); out(r.startOffset, r.endOffset, r.collapsed, why(() => new StaticRange({})));
        const u = new Int32Array([5, 0]), b = new BigInt64Array([1n]); out(Atomics.add(u, 0, 3), Atomics.load(u, 0), Atomics.compareExchange(u, 0, 8, 9), u[0], Atomics.exchange(u, 1, 7.9), u[1], String(Atomics.sub(b, 0, 3n)), String(b[0]), why(() => Atomics.load(u, 2)), why(() => Atomics.load(new Float32Array(1), 0)), why(() => Atomics.wait(u, 0, 0)));
        out(DOMQuad.fromRect({ x: 1, y: 2, width: 3, height: 4 }).getBounds().right, document.styleSheets instanceof StyleSheetList, [] instanceof MediaList, $('t').part.contains('b'), $('b').popoverTargetElement === $('pop'), $('b').popoverTargetAction);
        const d = $('d'); d.oncancel = (e) => { if (!d.ok) e.preventDefault(); }; d.showModal(); d.requestClose('no'); const open = d.open; d.ok = true; d.requestClose('yes'); out(open, d.open, d.returnValue, webkitURL === URL);
    </script></body>)");
    EXPECT_EQ(p.console, "log:1 3 false TypeError\nlog:5 8 8 9 0 7 1 -2 RangeError TypeError TypeError\nlog:4 true false true true toggle\nlog:true false yes true\n");
}

// A list that takes several: each its own, for scripts, and for what's sent.
TEST(Interfaces, ListsThatTakeSeveral) {
    Page p(R"(<body><form id=f><select id=s name=m multiple><option selected>a<option>b<option selected>c<option selected disabled>d</select></form><script>
        const s = document.getElementById('s'), o = s.options, on = () => [...s.selectedOptions].map((x) => x.text).join(''), sent = () => new FormData(document.getElementById('f')).getAll('m').join('');
        console.log(on(), s.selectedIndex, s.value, sent());
        o[1].selected = true; o[0].selected = false; console.log(on(), s.selectedIndex, sent());
        o[0].remove(); s.add(new Option('e', 'e', false, true)); console.log(on(), s.value, o.length);
        s.selectedIndex = 1; console.log(on()); s.selectedIndex = -1; console.log(on() === '', s.selectedIndex, sent() === '');
    </script></body>)");
    EXPECT_EQ(p.console, "log:acd 0 a ac\nlog:bcd 1 bc\nlog:bcde b 4\nlog:c\nlog:true -1 true\n");
}

// IndexedDB: everything a page keeps there, over a pretend browser's store.
struct IdbPage {
    IdbMemory store;
    std::vector<std::function<void()>> answers;
    int writes = 0;
    bool full = false;
    int calm = 80;              // turns with nothing said before it's taken to be over
    std::function<void()> also;   // on each turn
    std::unique_ptr<Page> page;
    std::string run(const std::string& script) {
        Page::more = [this](PageScript::Host& host) {
            host.idb = [this](const std::string& url, std::string request, std::function<void(std::optional<std::string>)> done) {
                EXPECT_EQ(url, "https://example.org/dir/page.html");
                if (request.starts_with('W')) ++writes;
                auto got = full && request.starts_with('W') ? std::nullopt : store.ask(request);
                answers.push_back([done, got = std::move(got)] { done(got); });
            };
        };
        page = std::make_unique<Page>("<body><script>const out = (...a) => console.log(a.map((x) => typeof x === 'string' ? x : JSON.stringify(x)).join(' '));"
            "const done = (r) => new Promise((ok, no) => { r.onsuccess = () => ok(r.result); r.onerror = (e) => { e.preventDefault(); e.stopPropagation(); no(r.error); }; });"
            "const ended = (t) => new Promise((ok) => { t.oncomplete = () => ok('complete'); t.onabort = () => ok('abort ' + (t.error ? t.error.name : null)); });"
            "const open = (name, v, up) => { const r = indexedDB.open(name, v); r.onupgradeneeded = (e) => up(r.result, r.transaction, e); return done(r); };"
            "const why = (f) => { try { f(); return 'nothing'; } catch (e) { return e.name; } };"
            "(async () => {" + script + "})().catch((e) => console.log('FAILED ' + e + ' ' + e.stack));</script></body>");
        Page::more = nullptr;
        for (int quiet = 0, i = 0; quiet < calm && i < 20000; ++i) {
            const bool any = !answers.empty();
            for (auto& f : std::exchange(answers, {})) f();
            const size_t was = page->console.size();
            page->script->tick();
            if (also) also();
            quiet = any || page->console.size() != was ? 0 : quiet + 1;
            if (!any) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return page->console;
    }
};

TEST(IndexedDb, StoresIndexesAndCursors) {
    IdbPage p;
    EXPECT_EQ(p.run(R"(
        const db = await open('shop', 2, (db, tx, e) => { out(e.oldVersion, e.newVersion, tx.mode); const s = db.createObjectStore('things', { keyPath: 'id', autoIncrement: true }); s.createIndex('price', 'price'); s.createIndex('tags', 'tags', { multiEntry: true }); s.createIndex('name', 'name', { unique: true }); db.createObjectStore('plain'); });
        out(db.name, db.version, [...db.objectStoreNames], db.objectStoreNames.contains('plain'));
        const t = db.transaction(['things', 'plain'], 'readwrite'), s = t.objectStore('things');
        out(await done(s.add({ name: '사과', price: 3, tags: ['red', 'fruit'] })), await done(s.add({ name: 'pear', price: 2, tags: ['fruit'] })), await done(s.put({ id: 10, name: 'car', price: 900, tags: [] })), await done(s.add({ name: 'plum', price: 3, tags: ['red', 'red'] })));
        out((await done(s.get(1))).name, await done(s.count()), await done(s.get(99)) === undefined);
        t.objectStore('plain').put('v', [1, 'a']); out(await ended(t));
        const r = db.transaction('things'), x = r.objectStore('things');
        out((await done(x.index('price').getAll(IDBKeyRange.bound(2, 3)))).map((v) => v.name), await done(x.index('tags').getAllKeys('red')), await done(x.index('price').count()), await done(x.index('name').getKey('car')));
        const walk = (src, ...a) => new Promise((ok) => { const l = []; src.openCursor(...a).onsuccess = (e) => { const c = e.target.result; if (!c) return ok(l); l.push([c.key, c.primaryKey]); c.continue(); }; });
        out(await walk(x.index('price'), null, 'prev'), await walk(x.index('price'), null, 'nextunique'), await walk(x.index('price'), null, 'prevunique'), await walk(x, IDBKeyRange.lowerBound(2, true)));
        const w = db.transaction('things', 'readwrite').objectStore('things');
        await new Promise((ok) => { w.openCursor().onsuccess = (e) => { const c = e.target.result; if (!c) return ok(); if (c.value.price === 3) c.update({ ...c.value, price: 4 }); else if (c.key === 2) c.delete(); c.continue(); }; });
        out((await done(w.getAll())).map((v) => [v.id, v.price]), await done(w.index('price').getAllKeys()), await done(w.index('tags').getAllKeys('fruit')));
        out(why(() => db.transaction('none')), why(() => db.transaction('things').objectStore('things').put({})), why(() => w.get({})), why(() => db.createObjectStore('q')), why(() => new IDBDatabase()));
        db.close();
    )"),
              "log:0 2 versionchange\n"
              "log:shop 2 [\"plain\",\"things\"] true\n"
              "log:1 2 10 11\n"
              "log:사과 4 true\n"
              "log:complete\n"
              "log:[\"pear\",\"사과\",\"plum\"] [1,11] 4 10\n"
              "log:[[900,10],[3,11],[3,1],[2,2]] [[2,2],[3,1],[900,10]] [[900,10],[3,1],[2,2]] [[10,10],[11,11]]\n"
              "log:[[1,4],[10,900],[11,4]] [1,11,10] [1]\n"
              "log:NotFoundError ReadOnlyError DataError InvalidStateError TypeError\n");
}

TEST(IndexedDb, KeptTillTheNextTimeAndNothingHalfDone) {
    IdbPage p;
    EXPECT_EQ(p.run(R"(
        const db = await open('d', 1, (db) => { db.createObjectStore('s').createIndex('u', 'u', { unique: true }); });
        const t = db.transaction('s', 'readwrite'), s = t.objectStore('s');
        const v = { d: new Date(5), m: new Map([[1, { a: [1, , 3] }]]), s: new Set(['x']), b: new Uint8Array([0, 1, 255]), n: 12n, r: /a/gi, u: 1, half: '\uD800', blob: new Blob(['가나']), none: undefined }; v.self = v;
        s.put(v, 'v'); out(await ended(t));
        const a = db.transaction('s', 'readwrite'); a.objectStore('s').put({ u: 2 }, 'gone'); await done(a.objectStore('s').get('gone')); a.abort(); out(await ended(a));
        const c = db.transaction('s', 'readwrite'); c.objectStore('s').put({ u: 3 }, 'also gone'); c.objectStore('s').add({ u: 1 }, 'twice'); out(await ended(c));
        const k = db.transaction('s', 'readwrite'); let e; try { await done(k.objectStore('s').add({}, 'v')); } catch (x) { e = x.name; } k.objectStore('s').put(7, 'stays'); out(e, await ended(k));
        out(await done(db.transaction('s').objectStore('s').getAllKeys()));
    )"),
              "log:complete\nlog:abort null\nlog:abort ConstraintError\nlog:ConstraintError complete\nlog:[\"stays\",\"v\"]\n");
    // The page again, another time.
    EXPECT_EQ(p.run(R"(
        out(await indexedDB.databases());
        let up = false; const db = await open('d', undefined, () => { up = true; }), v = await done(db.transaction('s').objectStore('s').get('v'));
        out(up, db.version, v.d.getTime(), [...v.m][0][1].a.length, 1 in [...v.m][0][1].a, v.s.has('x'), [...v.b], String(v.n), String(v.r), v.half.charCodeAt(0), v.self === v, 'none' in v, await v.blob.text());
        try { await open('d', 0.5, () => {}); } catch (e) { out(e.name); }
        const older = open('d', 3, (db, tx) => { out('up', db.version); db.deleteObjectStore('s'); db.createObjectStore('t'); tx.abort(); }).catch((e) => out(e.name));
        db.onversionchange = (e) => { out('asked', e.oldVersion, e.newVersion); db.close(); };
        await older;
        const again = await open('d', 3, (db, tx, e) => { out('from', e.oldVersion, [...db.objectStoreNames]); tx.objectStore('s').createIndex('v', '', { unique: false }); });
        out(await done(again.transaction('s').objectStore('s').index('v').getAll()));
        try { await open('d', 2, () => {}); } catch (e) { out(e.name); }
        const gone = indexedDB.deleteDatabase('d'); gone.onblocked = () => { out('blocked'); again.close(); }; await done(gone); out(await indexedDB.databases());
    )"),
              "log:[{\"name\":\"d\",\"version\":1}]\n"
              "log:false 1 5 3 false true [0,1,255] 12 /a/gi 55296 true true 가나\n"
              "log:TypeError\n"
              "log:asked 1 3\nlog:up 3\nlog:AbortError\n"
              "log:from 1 [\"s\"]\nlog:[7]\nlog:VersionError\nlog:blocked\nlog:[]\n");
    p.full = true;
    EXPECT_EQ(p.run("try { await open('x', 1, (db) => db.createObjectStore('s')); } catch (e) { out(e.name); } out((await indexedDB.databases()).length);"), "log:AbortError\nlog:0\n");
}

TEST(IndexedDb, KeysInOrderAndTransactionsInTurn) {
    IdbPage p;
    EXPECT_EQ(p.run(R"(
        const keys = [-Infinity, -2.5, -1, 0, 1e-9, 1, 255, 256, 1e300, Infinity, new Date(-1), new Date(1), '', '\0', 'a', 'a\0', 'aa', '~', '\u007f', 'é', '가', '\uffff', new Uint8Array([]), new Uint8Array([0]), new Uint8Array([0, 0]), new Uint8Array([0, 1]), new Uint8Array([1]), [], [1], [1, 'a'], [2], [[]]];
        const sorted = keys.slice().reverse().sort(indexedDB.cmp.bind(indexedDB)); let ok = 0; for (let i = 0; i < keys.length; i++) for (let j = 0; j < keys.length; j++) if (indexedDB.cmp(keys[i], keys[j]) === Math.sign(i - j)) ok++;
        out(ok === keys.length ** 2, why(() => indexedDB.cmp(NaN, 1)), why(() => indexedDB.cmp([1, , 2], 1)));
        const db = await open('k', 1, (db) => { db.createObjectStore('s'); db.createObjectStore('o'); });
        const t = db.transaction('s', 'readwrite'); for (const k of keys) t.objectStore('s').put(0, k); await ended(t);
        const back = await done(db.transaction('s').objectStore('s').getAllKeys()); out(back.length === keys.length, back.every((k, i) => i === 0 || indexedDB.cmp(back[i - 1], k) < 0), back[1], back.at(-1));
        const order = [], one = (name, mode, stores) => { const t = db.transaction(stores, mode); t.objectStore(stores[0]).get(1).onsuccess = () => order.push(name); return ended(t).then(() => order.push(name + '.')); };
        await Promise.all([one('w1', 'readwrite', ['s']), one('r1', 'readonly', ['s']), one('r2', 'readonly', ['s']), one('w2', 'readwrite', ['s'])]); out(order.indexOf('r1') > order.indexOf('w1.'), order.indexOf('w2') > order.indexOf('r2.'), order.length);
        const n = db.transaction('o', 'readwrite'), o = n.objectStore('o'); for (let i = 0; i < 300; i++) o.put(i, i); let sum = 0, steps = 0;
        await new Promise((ok) => { o.openCursor(IDBKeyRange.bound(50, 250)).onsuccess = (e) => { const c = e.target.result; if (!c) return ok(); sum += c.value; steps++; if (c.key === 100) c.advance(50); else if (c.key === 200) c.continue(245); else c.continue(); }; }); out(sum, steps);
        o.delete(IDBKeyRange.upperBound(200)); out(await done(o.count()), await ended(n)); const f = db.transaction('o'); out(why(() => f.objectStore('x')), await ended(f), why(() => f.objectStore('o')));
    )"),
              "log:true DataError DataError\nlog:true true -2.5 [[]]\nlog:true true 8\n"
              "log:" + std::to_string([] { int s = 0; for (int i = 50; i <= 250; ++i) if ((i <= 100) || (i >= 150 && i <= 200) || i >= 245) s += i; return s; }()) + " 108\n"
              "log:99 complete\nlog:NotFoundError complete InvalidStateError\n");
}

// A page and its worker: one store, each its turn (both add to what's there, at once), and
// a new version made by the worker is told to the page.
TEST(IndexedDb, AWorkerSharesItsPages) {
    IdbPage p;
    p.calm = 400 * kSlower;
    const std::string both = R"(
        const done = (r) => new Promise((ok, no) => { r.onsuccess = () => ok(r.result); r.onerror = () => no(r.error); });
        const opened = (v) => { const r = indexedDB.open('w', v); r.onupgradeneeded = () => { if (r.result.objectStoreNames.length) r.result.createObjectStore('new'); else { r.result.createObjectStore('n'); r.result.createObjectStore('l', { autoIncrement: true }); } }; return done(r); };
        const more = async (db, who) => { for (let i = 0; i < 20; i++) { const t = db.transaction(['n', 'l'], 'readwrite'), n = t.objectStore('n'); n.get('sum').onsuccess = (e) => n.put((e.target.result || 0) + 1, 'sum'); t.objectStore('l').add(who); await new Promise((ok, no) => { t.oncomplete = ok; t.onabort = () => no(t.error); }); } };
    )";
    EXPECT_EQ(p.run("const both = `" + both + R"(`;
        const { opened, more } = new Function(both + 'return { opened, more };')();
        const w = new Worker(URL.createObjectURL(new Blob([both + `
            onmessage = async (e) => { try {
                if (e.data === 'more') { const db = await opened(1); await more(db, 'w'); db.close(); postMessage('more ' + (typeof indexedDB) + ' ' + (self.IDBKeyRange === IDBKeyRange)); }
                else { const db = await opened(2); postMessage('now ' + db.version + ' ' + [...db.objectStoreNames]); }
            } catch (x) { postMessage('failed ' + x); } };`])));
        const said = () => new Promise((ok) => { w.onmessage = (e) => ok(e.data); });
        const first = said(); w.postMessage('more');
        const db = await opened(1); await more(db, 'p'); out(await first);
        const t = db.transaction(['n', 'l']); out(await done(t.objectStore('n').get('sum')), await done(t.objectStore('l').count()), (await done(t.objectStore('l').getAllKeys())).at(-1));
        const told = new Promise((ok) => { db.onversionchange = (e) => ok('told ' + e.oldVersion + ' ' + e.newVersion); });
        const second = said(); w.postMessage('version'); out(await second);
        out(await ended(db.transaction('n').objectStore('n').get('sum').transaction), await told, why(() => db.transaction('n')));
    )"),
              "log:more object true\nlog:40 40 40\nlog:now 2 l,n,new\nlog:abort AbortError told 1 2 InvalidStateError\n");
}

// Two tabs, starting at once with nothing there yet, and both adding.
TEST(IndexedDb, TwoTabsTakeTurns) {
    IdbPage a, b;
    a.calm = 400;
    const std::string script = R"(
        const db = await open('t', 1, (db) => { out('made'); db.createObjectStore('l', { autoIncrement: true }); });
        for (let i = 0; i < 20; i++) { const t = db.transaction('l', 'readwrite'); t.objectStore('l').add(i); await ended(t); }
        const t = db.transaction('l'); t.objectStore('l').count(); out(await ended(t));
        await new Promise((ok) => setTimeout(ok, 150)); out(await done(db.transaction('l').objectStore('l').count()));
    )";
    // (The other's requests go to the first one's store.)
    std::vector<std::function<void()>> answers;
    Page::more = [&](PageScript::Host& host) {
        host.idb = [&](const std::string&, std::string request, std::function<void(std::optional<std::string>)> done) {
            answers.push_back([done, got = a.store.ask(request)] { done(got); });
        };
    };
    Page other("<body><script>const out = (x) => console.log(x), done = (r) => new Promise((ok, no) => { r.onsuccess = () => ok(r.result); r.onerror = () => no(r.error); }), ended = (t) => new Promise((ok) => { t.oncomplete = () => ok('complete'); t.onabort = () => ok('abort'); }), open = (n, v, up) => { const r = indexedDB.open(n, v); r.onupgradeneeded = () => up(r.result); return done(r); };"
               "(async () => {" + script + "})().catch((e) => out('FAILED ' + e));</script></body>");
    Page::more = nullptr;
    a.also = [&] {
        for (auto& f : std::exchange(answers, {})) f();
        other.script->tick();
    };
    const std::string first = a.run(script);
    EXPECT_TRUE(first == "log:made\nlog:complete\nlog:40\n" || first == "log:complete\nlog:40\n") << first;
    EXPECT_TRUE(other.console == "log:made\nlog:complete\nlog:40\n" || other.console == "log:complete\nlog:40\n") << other.console;
    EXPECT_NE(first.size(), other.console.size());   // (made once)
}

TEST(IndexedDb, TurnsInTheirOrder) {
    using fbx::shared::IdbLocks;
    using namespace std::chrono_literals;
    IdbLocks l;
    const auto t = IdbLocks::Clock::now();
    EXPECT_TRUE(l.ask("a", "d", IdbLocks::Read, {"s"}, t));
    EXPECT_TRUE(l.ask("b", "d", IdbLocks::Read, {"s"}, t));
    EXPECT_FALSE(l.ask("w", "d", IdbLocks::Write, {"s"}, t));
    EXPECT_FALSE(l.ask("c", "d", IdbLocks::Read, {"s"}, t));    // (behind the one that waits to write)
    EXPECT_TRUE(l.ask("o", "d", IdbLocks::Write, {"other"}, t));
    EXPECT_TRUE(l.ask("e", "elsewhere", IdbLocks::Whole, {}, t));
    EXPECT_FALSE(l.ask("v", "d", IdbLocks::Whole, {}, t));
    l.done("a");
    EXPECT_FALSE(l.ask("w", "d", IdbLocks::Write, {"s"}, t + 1s));
    l.done("b");
    EXPECT_TRUE(l.ask("w", "d", IdbLocks::Write, {"s"}, t + 2s));
    EXPECT_TRUE(l.ask("w", "d", IdbLocks::Write, {"s"}, t + 15s));   // (still at it)
    EXPECT_FALSE(l.ask("c", "d", IdbLocks::Read, {"s"}, t + 34s));
    EXPECT_TRUE(l.ask("c", "d", IdbLocks::Read, {"s"}, t + 36s));    // (gone without a word)
}

// localStorage kept by the browser: read once, when first asked for; what's changed sent as the task ends.
TEST(Interfaces, StorageKeptBetweenRuns) {
    using Host = PageScript::Host;
    std::map<std::u16string, std::u16string> disk{{u"name", u"\uAC00"}, {u"old", u"1"}};
    std::string log;
    bool allowed = true, broken = false;
    Page::more = [&](Host& host) {
        host.storage_read = [&](const std::string& url) -> std::optional<std::vector<std::pair<std::u16string, std::u16string>>> {
            log += "read " + url + "\n";
            if (!allowed) return std::nullopt;
            return std::vector<std::pair<std::u16string, std::u16string>>(disk.begin(), disk.end());
        };
        host.storage_write = [&](const std::string&, const std::vector<Host::StorageChange>& changes) {
            log += "write " + std::to_string(changes.size()) + "\n";
            if (broken) return false;
            for (const auto& c : changes) {
                if (c.kind == Host::StorageChange::Clear) disk.clear();
                else if (c.kind == Host::StorageChange::Remove) disk.erase(c.key);
                else disk[c.key] = c.value;
            }
            return true;
        };
    };
    {
        Page p("<body><script>sessionStorage.s = 1; console.log('none asked')</script></body>");
        EXPECT_EQ(log, "");
    }
    {
        Page p(R"(<body><script>console.log(localStorage.name === '\uAC00', localStorage.length); for (let i = 0; i < 50; i++) localStorage.count = i;
            localStorage.count = 49; delete localStorage.old; delete localStorage.none; localStorage.half = '\uD800';</script></body>)");
        EXPECT_EQ(p.console, "log:true 2\n");
        EXPECT_EQ(log, "read https://example.org/dir/page.html\nwrite 3\n");   // (the count once, and nothing for what didn't change)
        EXPECT_EQ(disk, (std::map<std::u16string, std::u16string>{{u"name", u"\uAC00"}, {u"count", u"49"}, {u"half", std::u16string(1, char16_t(0xD800))}}));
    }
    disk[u"other"] = u"tab";   // another tab's, meanwhile
    {
        Page p("<body><b id=b onclick='localStorage.b = 2'></b><b id=c onclick='localStorage.c = 3'></b><script>console.log(localStorage.other, localStorage.count, sessionStorage.length); localStorage.clear(); localStorage.a = 1;</script></body>");
        EXPECT_EQ(p.console, "log:tab 49 1\n");
        EXPECT_EQ(disk, (std::map<std::u16string, std::u16string>{{u"a", u"1"}}));
        broken = true;
        p.script->click(p.byId("b"), 0, 0);
        broken = false;
        p.script->click(p.byId("c"), 0, 0);
        EXPECT_EQ(disk.size(), 3u);   // what couldn't be sent went with the next
    }
    allowed = false;   // a frame of another site: its own while the page is there, and none of it sent
    log.clear();
    {
        Page p("<body><b id=b onclick='localStorage.clear(); sessionStorage.clear()'></b><script>localStorage.x = 1; console.log(localStorage.x); try { localStorage.big = 'x'.repeat(6 << 20) } catch (e) { console.log(String(e).includes('Quota'), localStorage.big) }</script></body>");
        EXPECT_EQ(p.console, "log:1\nlog:true undefined\n");
        EXPECT_EQ(log, "read https://example.org/dir/page.html\n");
        p.script->click(p.byId("b"), 0, 0);
    }
    Page::more = nullptr;
}

// localStorage's own properties; a style rule's declarations; XML; numbers and days as written elsewhere.
TEST(Interfaces, StorageRulesAndLanguages) {
    Page p(R"(<body><script>
        const l = localStorage, out = (...a) => console.log(a.map(String).join('|'));
        l.clear(); l.token = 5; out(l.getItem('token'), l.token, typeof l.token, l.length, 'token' in l, l.none, l.hasOwnProperty('token')); l.setItem('b', 'c'); out(Object.keys(l), JSON.stringify(l));
        delete l.token; out(l.getItem('token'), l.length, l instanceof Storage); const set = Storage.prototype.setItem; Storage.prototype.setItem = function (k, v) { return set.call(this, k, v + '!'); }; l.setItem('q', 'w'); out(l.q); l.clear(); out(l.length);
        const s = new CSSStyleSheet(); s.replaceSync('a{color:red;margin:1px} @media print{b{top:0}i{left:0}} @keyframes k{from{top:0}}');
        out(s.cssRules[0].style.color, s.cssRules[0].style.marginTop, s.cssRules[1].cssRules.length, s.cssRules[1].cssRules[1].selectorText, s.cssRules[1].conditionText, s.cssRules[1].media.mediaText, s.cssRules[2].name, s.cssRules[1].style);
        out(new XMLSerializer().serializeToString(new DOMParser().parseFromString('<r a="1&amp;2"><b/>x&lt;</r>', 'text/xml')), new XMLSerializer().serializeToString(document.createElement('br')));
        const n = (v, t, o) => v.toLocaleString(t, o).replaceAll('\u00A0', '_'), d = new Date(2026, 0, 2, 15, 4, 5);
        out(n(1234.5, 'de-DE'), n(1234.5, 'de-DE', { style: 'currency', currency: 'EUR' }), n(1234.5, 'fr-FR'), n(1234.5, 'en-US'), n(1234567, 'ko-KR'));
        out(...['sv-SE', 'en-CA', 'en-GB', 'de-DE', 'ja-JP', 'en-US', 'ko-KR'].map((t) => d.toLocaleDateString(t))); out(d.toLocaleString('sv-SE'), d.toLocaleTimeString('en-GB'), d.toLocaleTimeString('en-US'));
        out(new Intl.ListFormat('ko').format(['a', 'b', 'c']), new Intl.ListFormat('en').format(['a', 'b', 'c']));
    </script>)");
    EXPECT_EQ(p.console,
              "log:5|5|string|1|true|undefined|true\nlog:b,token|{\"b\":\"c\",\"token\":\"5\"}\nlog:null|1|true\nlog:w!\nlog:0\nlog:red|1px|2|i|print|print|k|undefined\n"
              "log:<r a=\"1&amp;2\"><b/>x&lt;</r>|<br xmlns=\"http://www.w3.org/1999/xhtml\" />\n"
              "log:1.234,5|1.234,50_€|1_234,5|1,234.5|1,234,567\nlog:2026-01-02|2026-01-02|02/01/2026|2.1.2026|2026/1/2|1/2/2026|2026. 1. 2.\n"
              "log:2026-01-02 15:04:05|15:04:05|3:04:05 PM\nlog:a, b 및 c|a, b, and c\n");
}

// The caret moved by a script, as editors ask for what's before it to delete it.
TEST(Interfaces, SelectionModify) {
    Page p(R"(<body><div id=e contenteditable><p id=a>Hello, big <b>wor</b>ld</p><p id=c>한글 👨‍👩‍👧x</p></div><script>
        getComputedStyle = (e) => ({ display: e.nodeName === 'B' ? 'inline' : 'block' });   // (nothing's laid out here)
        const s = getSelection(), $ = (i) => document.getElementById(i), out = [], a = $('a'), c = $('c').firstChild;
        const go = (n, o, ...m) => { s.collapse(n, o); s.modify(...m); out.push(s.getRangeAt(0) + '@' + s.focusNode.data.length + ':' + s.focusOffset); };
        go(a.lastChild, 1, 'extend', 'backward', 'character'); go(a.lastChild, 0, 'extend', 'backward', 'character');
        go(a.lastChild, 2, 'extend', 'backward', 'word'); go(a.firstChild, 5, 'extend', 'forward', 'word'); go(a.firstChild, 0, 'extend', 'right', 'word');
        go(c, 0, 'extend', 'backward', 'character'); go(c, c.data.length - 1, 'extend', 'backward', 'character'); go(c, 2, 'extend', 'left', 'character');
        go(a.lastChild, 1, 'extend', 'backward', 'lineboundary'); go(a.firstChild, 7, 'extend', 'forward', 'paragraphboundary'); go(c, 1, 'move', 'forward', 'character');
        s.selectAllChildren(a); s.modify('move', 'forward', 'character'); out.push(s.isCollapsed);
        console.log(out.join('|')); const g = (t, granularity) => [...new Intl.Segmenter('ko', { granularity }).segment(t)].map((x) => x.segment).join('|');
        console.log(g('a👨‍👩‍👧🇰🇷é한각', 'grapheme').split('|').length, g("Hello, it's  3.5!", 'word'));
    </script>)");
    EXPECT_EQ(p.console, "log:l@2:0|r@3:2|world@3:0|, big@11:10|Hello@11:5|@2:2|👨‍👩‍👧@12:3|글@12:1|Hello, big worl@11:0|big world@2:2|@12:2|true\nlog:6 Hello|,| |it's|  |3.5|!\n");
}

// element.style where one declaration says several properties, as browsers have it.
TEST(Interfaces, StylesOfSeveralProperties) {
    const auto style = [](const std::string& css, const std::string& does, const std::string& asks) {
        Page p("<body><p id=x style='" + css + "'></p><script>const s = document.getElementById('x').style;" + does + ";console.log([" + asks + "].join('|'), '/', s.cssText);</script>");
        return p.console.size() > 5 ? p.console.substr(4, p.console.size() - 5) : p.console;
    };
    EXPECT_EQ(style("margin:1px 2px", "", "s.marginTop, s.marginLeft, s.margin"), "1px|2px|1px 2px / margin: 1px 2px;");
    EXPECT_EQ(style("background-color:red", "s.background = ''", "s.backgroundColor"), " / ");
    EXPECT_EQ(style("background:red", "", "s.backgroundColor"), "red / background: red;");
    EXPECT_EQ(style("margin:5px;margin-top:1px", "s.margin = '9px'", "s.marginTop"), "9px / margin: 9px;");
    EXPECT_EQ(style("margin-top:1px;margin:5px", "s.marginTop = '2px'", "s.marginTop, s.margin"), "2px|2px 5px 5px / margin: 5px; margin-top: 2px;");
    EXPECT_EQ(style("margin:1px 2px 3px 4px", "s.marginLeft = ''", "s.marginLeft, s.marginRight"), "|2px / margin-top: 1px; margin-right: 2px; margin-bottom: 3px;");
    EXPECT_EQ(style("border:1px solid rgb(1, 2, 3)", "", "s.borderTopWidth, s.borderLeftStyle, s.borderBottomColor"), "1px|solid|rgb(1, 2, 3) / border: 1px solid rgb(1, 2, 3);");
    EXPECT_EQ(style("border-radius:4px;border:0;border-collapse:collapse", "s.border = ''", "s.borderRadius"), "4px / border-radius: 4px; border-collapse: collapse;");
    EXPECT_EQ(style("overflow:hidden;color:red", "s.color = 'blue'", "s.overflowX, s.length, s.item(1)"), "hidden|2|color / overflow: hidden; color: blue;");
    EXPECT_EQ(style("margin:var(--a)", "", "s.marginTop"), " / margin: var(--a);");
}

// Text with line ends in it, put in by a script; and amounts as they're written.
TEST(Interfaces, LinesAndAmounts) {
    Page p("<body><p id=x></p><script>const x = document.getElementById('x'), n = (v, o, l = 'ko-KR') => new Intl.NumberFormat(l, o).format(v);"
           "x.innerText = 'a<b\\nc\\r\\nd'; console.log(x.innerHTML, x.childNodes.length); x.innerText = 'e & f'; console.log(x.innerHTML);"
           "console.log(n(1234567, { style: 'currency', currency: 'KRW' }), n(1234.5, { style: 'currency', currency: 'USD' }, 'en-US'), n(1000, { style: 'currency', currency: 'USD', maximumFractionDigits: 0 }, 'en-US'));"
           "console.log(n(1234567, { notation: 'compact' }), n(12345, { notation: 'compact' }), n(1234567, { notation: 'compact' }, 'en-US'), n(5, { style: 'unit', unit: 'kilometer' }));"
           "console.log(new Intl.NumberFormat('ko-KR', { style: 'currency', currency: 'KRW' }).formatToParts(-1234).map((p) => p.type + ':' + p.value).join(' '));</script>");
    EXPECT_EQ(p.console, "log:a&lt;b<br>c<br>d 5\nlog:e &amp; f\nlog:\xE2\x82\xA9" "1,234,567 $1,234.50 $1,000\nlog:123\xEB\xA7\x8C 1.2\xEB\xA7\x8C 1.2M 5 km\n"
                         "log:minusSign:- currency:\xE2\x82\xA9 integer:1 group:, integer:234\n");
}

// A page's own "Copy" button, both ways there are; and it hears of the person's copying, cutting and pasting.
TEST(Interfaces, CopyingByAPagesButton) {
    const std::string body = "<body><p id=t>a <b>b</b></p><textarea id=f>one two</textarea><script>const $ = (i) => document.getElementById(i), s = getSelection();";
    {
        Page p(body + "navigator.clipboard.writeText('hello').then(() => console.log('ok'), (e) => console.log(e.name));"
                      "navigator.clipboard.readText().catch((e) => console.log(e.name)); console.log(document.queryCommandSupported('copy'), navigator.clipboard instanceof Clipboard);</script>");
        EXPECT_EQ(p.clip, "hello");
        EXPECT_NE(p.console.find("log:true true\n"), std::string::npos) << p.console;
        EXPECT_NE(p.console.find("log:ok\n"), std::string::npos) << p.console;
        EXPECT_NE(p.console.find("log:NotAllowedError\n"), std::string::npos) << p.console;
    }
    {
        Page p(body + "$('f').focus(); $('f').setSelectionRange(4, 7); console.log(document.execCommand('copy'));</script>");
        EXPECT_EQ(p.clip, "two");
        EXPECT_EQ(p.console, "log:true\n");
    }
    {
        Page p(body + "$('f').focus(); $('f').setSelectionRange(3, 7); console.log(document.execCommand('cut'), $('f').value);</script>");
        EXPECT_EQ(p.clip, " two");
        EXPECT_EQ(p.console, "log:true one\n");
    }
    {
        Page p(body + "s.selectAllChildren($('t')); console.log(document.execCommand('copy'));</script>");
        EXPECT_TRUE(p.clip.ends_with(" as a <b>b</b>")) << p.clip;
    }
    {
        Page p(body + "document.addEventListener('copy', (e) => { e.clipboardData.setData('text/plain', 'mine'); e.preventDefault(); console.log(e instanceof ClipboardEvent, e.isTrusted); });"
                      "console.log(document.execCommand('copy'));</script>");
        EXPECT_EQ(p.clip, "mine");
        EXPECT_EQ(p.console, "log:true false\nlog:true\n");
        const auto own = p.script->copying(p.byId("t"), false);
        ASSERT_TRUE(own);
        EXPECT_EQ(own->text, "mine");
        EXPECT_FALSE(p.script->copying(p.byId("t"), true));   // (cutting is another event)
    }
    {
        Page p(body + "$('f').addEventListener('paste', (e) => { console.log(e.clipboardData.getData('text'), e instanceof ClipboardEvent); if (e.clipboardData.getData('text/plain') === 'no') e.preventDefault(); });</script>");
        EXPECT_TRUE(p.script->pasting(p.byId("f"), "yes"));
        EXPECT_FALSE(p.script->pasting(p.byId("f"), "no"));
        EXPECT_EQ(p.console, "log:yes true\nlog:no true\n");
    }
}

// What's copied keeps how it's marked, and is put in as it was; nothing that runs comes along.
TEST(Interfaces, CopiedAndPastedWithHowItLooks) {
    const auto copied = [](const std::string& html, const std::string& select) {
        Page p("<body>" + html + "<script>const s = getSelection(), $ = (i) => document.getElementById(i);" + select + "</script>");
        return p.script->copied(p.byId("box")->parent->parent->parent);
    };
    const std::string all = "s.selectAllChildren($('box'));";
    EXPECT_EQ(copied("<div id=box>a<b>bcd</b></div>", "s.setBaseAndExtent($('box').childNodes[1].firstChild, 1, $('box').childNodes[1].firstChild, 2);"), "<b>c</b>");
    EXPECT_EQ(copied("<div id=box><p class=k id=z onclick='x()'>a</p><p>b<script>1</script></p></div>", all), "<p>a</p><p>b</p>");
    EXPECT_EQ(copied("<ul id=box><li>a</li>\n<li>b</li></ul>", all), "<ul><li>a</li><li>b</li></ul>");
    EXPECT_EQ(copied("<div id=box>a</div>", ""), "");
    EXPECT_EQ(copied("<p id=box><span>a</span><span>b</span> <a href='https://a.test/x'>c</a></p>", "s.setBaseAndExtent($('box').firstChild.firstChild, 0, $('box').lastChild.firstChild, 1);"),
              "ab <a href=\"https://a.test/x\">c</a>");
    const auto pasted = [](const std::string& box, const std::string& html, const std::string& at) {
        Page p("<body><div id=box contenteditable>" + box + "</div><script>const box = document.getElementById('box'), s = getSelection(); let t = box; while (t.firstChild) t = t.firstChild; s.collapse(t, " + at + ");"
               "box.addEventListener('paste', (e) => console.log(e.clipboardData.getData('text/html')));</script>");
        (void)p.script->edit(p.byId("box"), "insertFromPaste", "plain", 0, html);
        (void)p.script->edit(p.byId("box"), "insertText", "!");
        const std::string said = p.console;
        EXPECT_EQ(said.find("onerror"), std::string::npos) << said;
        return serializeChildren(*p.byId("box"));
    };
    EXPECT_EQ(pasted("<p>ad</p>", "b<i>c</i>", "1"), "<p>ab<i>c</i>!d</p>");
    EXPECT_EQ(pasted("<p>ad</p>", "<p>b<i>c</i></p>", "1"), "<p>ab<i>c</i>!d</p>");
    EXPECT_EQ(pasted("<p>ad</p>", "<p>b</p><h2>x</h2><p>c</p>", "1"), "<p>ab</p><h2>x</h2><p>c!d</p>");
    EXPECT_EQ(pasted("<p>ad</p>", "<p>b</p><p>c</p>", "2"), "<p>adb</p><p>c!</p>");
    EXPECT_EQ(pasted("<ul><li>ad</li></ul>", "<ul><li>b</li><li>c</li></ul>", "1"), "<ul><li>ab</li><li>c!d</li></ul>");
    EXPECT_EQ(pasted("<table><tbody><tr><td>a</td></tr></tbody></table>", "<p>b</p><p>c</p>", "1"), "<table><tbody><tr><td>a<p>b</p><p>c!</p></td></tr></tbody></table>");
    EXPECT_EQ(pasted("<p>a</p>", "<b onclick='x()' id=q class=w>b</b><img src=x onerror='x()'><script>x()</script><style>*{}</style><iframe src=/></iframe>"
                                 "<a href='javascript:x()'>c</a><a href='https://a.test/' target=_top>d</a><span style='color:red;position:fixed;background-image:url(//e.test)'>e</span>", "1").find("position"), std::string::npos);
    const std::string safe = pasted("<p>a</p>", "<b onclick='x()' id=q class=w>b</b><script>x()</script><iframe src=/></iframe><a href='javascript:x()'>c</a>"
                                                "<a href='https://a.test/' target=_top>d</a><svg onload='x()'></svg><span style='color:red;position:fixed;background-image:url(//e.test)'>e</span>", "1");
    EXPECT_EQ(safe, "<p>a<b>b</b>c<a href=\"https://a.test/\">d</a><span style=\"color: red;\">e</span>!</p>");
}

// The page's scripts hear of it first, and may do it themselves; after, that it's done.
TEST(Interfaces, WritingIsToldToThePage) {
    Page p("<body><div id=box contenteditable>ab</div><p id=no>x</p><script>const box = document.getElementById('box');"
           "for (const t of ['beforeinput', 'input', 'paste']) box.addEventListener(t, (e) => { console.log(t, e.inputType, e.data, box.textContent, e.isTrusted, e.clipboardData ? e.clipboardData.getData('text/plain') : '-');"
           "  if (e.data === 'no' || t === 'paste' && e.clipboardData.getData('text/plain') === 'mine') e.preventDefault(); });</script>");
    EXPECT_TRUE(p.script->edit(p.byId("box"), "insertText", "c"));
    EXPECT_FALSE(p.script->edit(p.byId("box"), "insertText", "no"));
    EXPECT_FALSE(p.script->edit(p.byId("box"), "insertFromPaste", "mine"));
    EXPECT_FALSE(p.script->edit(p.byId("no"), "insertText", "c"));
    EXPECT_TRUE(p.script->edit(p.byId("box"), "insertText", "\xEA\xB0\x80", 0));
    EXPECT_TRUE(p.script->edit(p.byId("box"), "insertText", "\xEA\xB0\x81", 1));   // (an input method: one put together further)
    EXPECT_EQ(p.console,
              "log:beforeinput insertText c ab true -\nlog:input insertText c abc true -\nlog:beforeinput insertText no abc true -\nlog:paste undefined undefined abc true mine\n"
              "log:beforeinput insertText \xEA\xB0\x80 abc true -\nlog:input insertText \xEA\xB0\x80 abc\xEA\xB0\x80 true -\n"
              "log:beforeinput insertText \xEA\xB0\x81 abc\xEA\xB0\x80 true -\nlog:input insertText \xEA\xB0\x81 abc\xEA\xB0\x81 true -\n");
}

// A box that scrolls by itself: scripts see how far, and scroll it; it's told once a turn,
// itself only (scroll doesn't bubble from an element).
TEST(Interfaces, BoxesThatScroll) {
    Page p("<body><div id=scrolls><p id=in>x</p></div><div id=other></div><script>const b = document.getElementById('scrolls'), o = document.getElementById('other');"
           "const at = (what) => console.log(what, b.scrollLeft, b.scrollTop);"
           "b.addEventListener('scroll', (e) => at('told ' + (e.target === b) + ' ' + e.bubbles)); document.addEventListener('scroll', () => console.log('page told'));"
           "console.log(b.scrollWidth, b.scrollHeight, typeof b.scrollTo);"
           "b.scrollTop = 40; b.scrollTop += 10; at('set'); b.scrollTo(5, 60); at('to'); b.scrollTo({ top: 70 }); at('top only'); b.scrollBy({ left: 1, top: 2 }); at('by');"
           "b.scrollTop = b.scrollHeight; at('end'); b.scrollTop = -9; b.scrollLeft = NaN; at('start'); b.scrollTop = 7;"
           "o.scrollTop = 30; console.log(o.scrollTop);</script>");
    for (int i = 0; i < 3; ++i) p.script->tick(true);
    EXPECT_EQ(p.console, "log:300 900 function\nlog:set 0 50\nlog:to 5 60\nlog:top only 5 70\nlog:by 6 72\nlog:end 6 800\nlog:start 0 0\nlog:0\nlog:told true false 0 7\n");
}

// A blank frame's document is the page's scripts' too, and has a selection of its own.
TEST(Interfaces, TextSelectedInABlankFrame) {
    Page p("<body><p id=a>out</p><iframe id=f></iframe><script>const d = f.contentDocument, w = f.contentWindow; d.body.innerHTML = '<p>in it</p>';"
           "const show = (n, s) => console.log(n, s.type, JSON.stringify(String(s)), s.anchorOffset, s.focusOffset);"
           "document.addEventListener('selectionchange', () => show('page', getSelection()));"
           "d.addEventListener('selectionchange', () => show('frame', w.getSelection()));"
           "console.log(w.getSelection() === d.getSelection(), getSelection() === document.getSelection(), d.getSelection() === getSelection());"
           "a.onclick = () => w.getSelection().selectAllChildren(d.body.firstChild);</script>");
    const auto told = [&] {
        for (int i = 0; i < 3; ++i) p.script->tick(true);
        return std::exchange(p.console, {});
    };
    EXPECT_EQ(told(), "log:true true false\n");
    const Node* out = p.byId("a")->children[0];
    p.selected = PageScript::Host::PageSelection{out, 0, out, 2, "ou"};
    p.script->pageSelectionMoved();
    EXPECT_EQ(told(), "log:page Range \"ou\" 0 2\n");
    // In the frame now: the page has nothing selected, and each is told.
    p.script->click(p.byId("a"), 0, 0);
    ASSERT_TRUE(p.selected);
    EXPECT_EQ(p.selected->anchor->data, "in it");
    EXPECT_EQ(p.selected->focus_at, 5u);
    p.script->pageSelectionMoved();
    EXPECT_EQ(told(), "log:page None \"\" 0 0\nlog:frame Range \"as drawn\" 0 1\n");
    p.selected.reset();
    p.script->pageSelectionMoved();
    EXPECT_EQ(told(), "log:frame None \"\" 0 0\n");
}

TEST(Interfaces, AttributeNodesAreLive) {
    Page p("<body><a id=a href=/q>x</a><script>"
           "const h = a.getAttributeNode('href'); h.value = '/z'; console.log(a.getAttribute('href'), h === a.attributes.href, h.ownerElement === a);"
           "a.removeAttributeNode(h); console.log(a.hasAttribute('href'), h.ownerElement, h.value);"
           "const n = document.createAttribute('rel'); n.value = 'me'; a.attributes.setNamedItem(n); console.log(a.rel, a.ariaLabel);"
           "a.ariaLabel = 'x'; console.log(a.getAttribute('aria-label'));</script>");
    EXPECT_EQ(p.console, "log:/z true true\nlog:false null /z\nlog:me null\nlog:x\n");
}

TEST(Script, ChangesTheTree) {
    Page p(R"(<body><ul id=list><li>one</li></ul><p id=t class="a b">x</p>
        <script>
          const ul = document.getElementById('list');
          const li = document.createElement('li');
          li.textContent = 'two';
          ul.appendChild(li);
          ul.insertAdjacentHTML('beforeend', '<li class=n>three</li>');
          document.querySelector('#t').classList.add('c');
          document.querySelector('#t').classList.remove('a');
          document.querySelector('p').style.color = 'red';
          document.querySelector('p').setAttribute('data-k', 'v');
          document.querySelectorAll('li').forEach((e, i) => e.dataset && e.setAttribute('n', i));
          document.title = 'Changed';
        </script>)");
    EXPECT_EQ(p.console, "");
    const std::string b = p.body();
    EXPECT_NE(b.find(R"(<li n="1">two</li>)"), std::string::npos) << b;
    EXPECT_NE(b.find(R"(<li class="n" n="2">three</li>)"), std::string::npos) << b;
    EXPECT_NE(b.find(R"(class="b c")"), std::string::npos) << b;
    EXPECT_NE(b.find(R"(style="color: red;")"), std::string::npos) << b;
    EXPECT_TRUE(p.script->takeDirty());
}

// What changes nothing shown changes nothing to lay out again: an attribute set to the
// value it has, a <template> filled, an element out of the page changed.
TEST(Script, UnshownChangesLeaveItClean) {
    Page p(R"(<html lang=en><body><p id=t class=a>x</p><script>
        window.step = 0;
        const id = setInterval(() => {
          const t = document.getElementById('t');
          if (step == 0) { t.setAttribute('class', 'a'); document.documentElement.setAttribute('lang', 'en'); }
          if (step == 1) { const tpl = document.createElement('template'); tpl.innerHTML = '<b>hi</b>'; const d = document.createElement('div'); d.className = 'x'; d.textContent = 'y'; d.appendChild(document.createElement('i')); }
          if (step == 2) { t.className = 'b'; clearInterval(id); }
          step++;
        }, 1);
        </script>)");
    (void)p.script->takeDirty();
    int dirty_ticks = 0;
    for (int i = 0; i < 200 && p.script->busy(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        p.script->tick();
        dirty_ticks += p.script->takeDirty();
    }
    EXPECT_FALSE(p.script->busy());
    EXPECT_EQ(dirty_ticks, 1);   // only the class really changed
}

TEST(Script, ReadsTheTree) {
    Page p(R"(<head><title> My  page </title></head><body><div id=a><span>x</span><b>y</b>text</div><a id=l href="../up.html">l</a>
        <script>
          const a = document.getElementById('a');
          console.log([a.children.length, a.childNodes.length, a.firstElementChild.tagName, a.lastChild.nodeType,
                       a.textContent, document.title, document.getElementById('l').href, a.innerHTML,
                       a.matches('div#a'), a.querySelector('b').closest('#a') === a, document.body.contains(a),
                       a.getBoundingClientRect().width, document.readyState, location.hostname, location.pathname].join('|'));
        </script>)");
    EXPECT_EQ(p.console, "log:2|3|SPAN|3|xytext|My page|https://example.org/up.html|<span>x</span><b>y</b>text|true|true|true|300|loading|example.org|/dir/page.html\n");
}

TEST(Script, EventsDispatchAndCancel) {
    Page p(R"(<body><div id=outer><button id=b>go</button></div><a id=l href=/x onclick="return false">x</a>
        <script>
          const log = [];
          document.getElementById('outer').addEventListener('click', e => log.push('outer-capture'), true);
          document.getElementById('outer').addEventListener('click', e => log.push('outer-bubble:' + e.target.id));
          document.getElementById('b').addEventListener('click', e => { log.push('button'); e.preventDefault(); });
          document.addEventListener('click', e => log.push('document'));
          window.addEventListener('DOMContentLoaded', () => log.push('ready'));
          window.onload = () => console.log(log.join(','));
          window.report = () => console.log(log.join(','));
        </script>)");
    EXPECT_EQ(p.console, "log:ready\n");
    EXPECT_FALSE(p.script->click(p.byId("b"), 5, 5));   // cancelled
    EXPECT_FALSE(p.script->click(p.byId("l"), 5, 5));   // onclick="return false"
    Page q(R"(<body><div id=d></div><script>
        document.getElementById('d').addEventListener('click', e => { e.stopPropagation(); console.log('d'); });
        document.body.addEventListener('click', () => console.log('body'));
        </script>)");
    EXPECT_TRUE(q.script->click(q.byId("d"), 1, 1));
    EXPECT_EQ(q.console, "log:d\n");
}

// What a script put on elements goes with them, once they're out of the page and nothing refers
// to any of what they're in; while something does, all of that tree has what it had.
TEST(Script, RemovedElementsLetGo) {
    Page p(R"(<body><div id=page><b id=inpage>x</b></div><button id=go>go</button><script>
          const refs = {}, held = {}, heard = [];
          const make = (name, keep) => {
            const top = document.createElement('div');
            top.innerHTML = '<p><i>a</i><b>b</b></p><template><u>c</u></template>';
            const i = top.querySelector('i'), data = {name};
            i.mine = data; i.addEventListener('ping', () => heard.push(name + i.mine.name));
            i.style.color = 'red'; i.classList.add('k'); i.attributes.length;
            const u = top.querySelector('template').content.firstChild; u.mine = data;
            const shadow = top.querySelector('p').attachShadow({mode: 'closed'});
            shadow.innerHTML = '<s>d</s>'; shadow.firstChild.mine = data;
            document.body.append(top); top.remove();
            refs[name] = new WeakRef(data);
            if (keep) held[name] = keep(top, i, u, shadow);
          };
          make('gone');
          make('top', top => top);
          make('style', (top, i) => i.style);
          make('template', (top, i, u) => u);
          make('shadow', (top, i, u, shadow) => shadow.firstChild);
          make('closure', top => () => top);
          make('timer', top => { setTimeout(() => top, 1e8); });
          // One that's seen by an observer alone goes, observer and all.
          (() => {
            const d = document.createElement('div'), data = {};
            new MutationObserver(() => [d, data]).observe(d, {childList: true}); refs.watched = new WeakRef(data);
          })();
          const inpage = document.getElementById('inpage');
          (() => { inpage.mine = {}; refs.inpage = new WeakRef(inpage.mine); })();
          (() => { const c = document.createElement('canvas'); c.width = c.height = 50; c.getContext('2d').fillRect(0, 0, 9, 9); held.context = c.getContext('2d'); })();
          let list; for (let i = 0; i < 150000; i++) list = {i};
          document.getElementById('go').onclick = () => {
            console.log('left', Object.keys(refs).filter(k => refs[k].deref()).join());
            const i = held.top.querySelector('i');
            i.dispatchEvent(new Event('ping'));
            console.log('heard', heard.join(), i.style.color, i.classList.contains('k'), i.mine === refs.top.deref(),
                        held.top.querySelector('template').content.firstChild.mine === i.mine);
            console.log('pixel', held.context.getImageData(1, 1, 1, 1).data[3], held.context.canvas.width);
            document.body.append(held.top); console.log('back', document.querySelector('body > div > p > i') === i);
          };
        </script>)");
    p.collected();
    (void)p.script->click(p.byId("go"), 1, 1);
    for (const char* want : {"log:left top,style,template,shadow,closure,timer,inpage\n", "log:heard toptop red true true true\n", "log:pixel 255 50\n", "log:back true\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << p.console;
}

// ... and what the elements themselves hold, once the page has been styled without them.
TEST(Script, RemovedElementsAreEmptied) {
    Page p(R"HTML(<body><div id=a class=x title=t>text <b id=ab>bold</b></div><div id=b><i id=bi>kept by a script</i></div><div id=c>moved</div>
        <div id=d><style>.z{}</style>d</div><div id=e><input id=ei value=v></div><div id=f>unstyled yet</div><div id=g title=g>g</div><div id=h title=h>h</div><div id=stays>s</div>
        <button id=go>1</button><button id=more>2</button><script>
        let held, list;
        go.onclick = () => {
            held = document.getElementById('bi');
            for (const id of ['a', 'b', 'd', 'e']) document.getElementById(id).remove();
            const c = document.getElementById('c'); c.remove(); document.body.append(c);
            // Taken out, then put into something else that's out.
            const g = document.getElementById('g'), h = document.getElementById('h'); g.remove(); h.remove(); h.append(g); g.remove(); h.append(g);
            stays.innerHTML = '<p>new</p>';
        };
        more.onclick = () => { document.getElementById('f')?.remove(); for (let i = 0; i < 40000; i++) list = {i}; };
        </script>)HTML");
    std::map<std::string, Node*> n;
    for (const char* id : {"a", "ab", "b", "bi", "c", "d", "e", "ei", "f", "g", "h", "stays"}) n[id] = p.byId(id);
    Node* const text = n["a"]->children[0];
    Node* const old = n["stays"]->children[0];
    (void)p.script->click(p.byId("go"), 1, 1);
    std::vector<const Node*> styles, others;
    (void)p.script->takeChanges(styles, others);
    for (int twice = 0; twice < 2; ++twice) {
        EXPECT_EQ(2u, n["a"]->children.size());
        // (Till there's enough to collect: a script's own collection may have come in between.)
        for (int i = 0; i < 20 && !p.script->rest(60'000); ++i) {
            (void)p.script->click(p.byId("more"), 1, 1);
            for (int k = 0; k < 40 && p.script->busy(); ++k) p.script->tick();
        }
        ASSERT_TRUE(p.script->rest(60'000));
        while (const auto wait = p.script->rest(60'000)) std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(*wait) + 10));
    }
    EXPECT_TRUE(n["a"]->children.empty() && n["a"]->attrs.empty() && n["ab"]->attrs.empty() && !n["ab"]->parent && text->data.empty());
    EXPECT_TRUE(n["ei"]->attrs.empty() && old->data.empty());
    EXPECT_TRUE(n["g"]->attrs.empty() && n["h"]->attrs.empty() && n["h"]->children.empty());
    EXPECT_EQ(1, std::ranges::count(p.let_go, std::pair<const Node*, size_t>(n["a"], 3)));   // (told of once, as it was)
    for (const char* id : {"b", "bi", "c", "d", "f", "stays"}) EXPECT_EQ(0, std::ranges::count(p.let_go, n[id], &std::pair<const Node*, size_t>::first)) << id;
    EXPECT_EQ(1u, n["b"]->children.size());               // (a script has something in it)
    EXPECT_EQ("kept by a script", n["bi"]->textContent());
    EXPECT_EQ("moved", n["c"]->textContent());
    EXPECT_FALSE(n["d"]->children.empty());               // (a sheet's)
    EXPECT_EQ("unstyled yet", n["f"]->textContent());    // (taken out since)
    EXPECT_EQ("new", n["stays"]->textContent());
}

// A canvas is a few objects and a lot of pixels: those count for when to look what's left over.
TEST(Script, RemovedCanvasesPixelsLetGo) {
    Page p(R"(<body><button id=go>go</button><script>
          const refs = [];
          for (let i = 0; i < 80; i++) (() => {
            const c = document.createElement('canvas'); c.width = c.height = 256;
            c.getContext('2d').fillRect(0, 0, 9, 9); document.body.append(c); c.remove(); refs.push(new WeakRef(c));
          })();
          document.getElementById('go').onclick = () => console.log('left', refs.filter(r => r.deref()).length);
        </script>)");
    p.collected();
    (void)p.script->click(p.byId("go"), 1, 1);
    EXPECT_NE(p.console.find("log:left 0\n"), std::string::npos) << p.console;
}

TEST(Script, RestFreesWhatsLeftOver) {
    Page p(R"(<body><p id=x></p><script>
        const kept = [];
        for (let i = 0; i < 150000; ++i) { const o = {i}; if (i % 1000 == 0) kept.push(o); }
        </script>)");
    for (int i = 0; i < 40 && p.script->busy(); ++i) p.script->tick();
    // Not right after it has loaded, nor while the page is being used.
    const auto first = p.script->rest(60'000);
    ASSERT_TRUE(first.has_value());
    EXPECT_GT(*first, 1000);
    std::this_thread::sleep_for(std::chrono::milliseconds(3100));
    const auto used = p.script->rest(0);
    ASSERT_TRUE(used.has_value());
    EXPECT_GT(*used, 1000);
    // Then once, and there's nothing more to do.
    EXPECT_TRUE(p.rested());
    EXPECT_FALSE(p.script->rest(60'000).has_value());
    const auto r = p.script->rest(0);
    EXPECT_FALSE(r.has_value());   // so little is left that it isn't worth another
}

TEST(Script, WindowOpenAsksTheBrowser) {
    // A page's window.open goes to the browser (a tab, if it allows one), with the address
    // made whole; the page gets no window back. Without an address, nothing's asked for.
    Page p(R"(<body><script>
        console.log(window.open('next.html?x=1', '_blank'), window.open());
        </script>)");
    EXPECT_EQ(p.console, "log:null null\n");
    ASSERT_EQ(p.opened.size(), 1u);
    EXPECT_EQ(p.opened[0], "https://example.org/dir/next.html?x=1");
}

TEST(Script, HiddenPagesSayItAndSlowDown) {
    // Behind another tab: document.hidden, visibilityState and visibilitychange say so; a
    // 10 ms interval waits (at most once a second) and animation frames wait. Shown: as
    // before. Each change logs what ran since the last.
    Page p(R"(<body><script>
        let ticks = 0, frames = 0;
        document.addEventListener('visibilitychange', () => {
            console.log(document.hidden, document.visibilityState, ticks > 5 ? 'many' : ticks, frames > 0 ? 'ran' : frames);
            ticks = 0;
            frames = 0;
            requestAnimationFrame(() => ++frames);
        });
        setInterval(() => ++ticks, 10);
        </script>)");
    const auto run = [&](int ms) {
        for (int i = 0; i < ms / 10; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            p.script->tick();
        }
    };
    p.script->setHidden(true);
    run(600);
    p.script->setHidden(false);
    run(300);
    p.script->setHidden(true);
    EXPECT_EQ(p.console, "log:true hidden 0 0\nlog:false visible 0 0\nlog:true hidden many ran\n");
}

TEST(Script, TimersRunInOrder) {
    Page p(R"(<body><script>
        const out = [];
        setTimeout(() => out.push('b'), 200);
        setTimeout(() => out.push('a'), 0);
        const id = setInterval(() => { out.push('i'); if (out.filter(x => x == 'i').length == 2) clearInterval(id); }, 5);
        requestAnimationFrame(t => out.push('raf'));
        queueMicrotask(() => out.push('micro'));
        setTimeout(() => console.log(out.join(',')), 400);
        </script>)");
    // (The late timers far enough apart that a machine busy with something else, stalling
    // a tick for tens of milliseconds, can't put the interval's second turn after them.)
    for (int i = 0; i < 400 && p.script->busy(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        p.script->tick();
    }
    EXPECT_FALSE(p.script->busy());
    // Microtasks first, the 0ms timer before the 5ms ones, the 200ms one last; the frame
    // somewhere in between, as its timing has it.
    std::string order = p.console;
    const size_t raf = order.find("raf,");
    ASSERT_NE(raf, std::string::npos) << order;
    order.erase(raf, 4);
    EXPECT_EQ(order, "log:micro,a,i,i,b\n");
}

TEST(Script, FormsAndExternalScripts) {
    Page p(R"(<body><form id=f action=/s><input id=q name=q value=start><input type=checkbox id=c>
        <select id=s><option value=1>one<option value=2>two</select></form>
        <script src=lib.js></script>
        <script>
          const q = document.getElementById('q');
          console.log(q.value, typeof fromLib);
          q.value = 'typed';
          document.getElementById('c').checked = true;
          document.getElementById('s').value = '2';
          document.getElementById('f').addEventListener('submit', e => { e.preventDefault(); console.log('stopped'); });
        </script>)", "var fromLib = 1;");
    EXPECT_EQ(p.console, "log:start number\n");
    EXPECT_EQ(p.forms.value(p.byId("q")), "typed");
    EXPECT_TRUE(p.forms.checked(p.byId("c")));
    EXPECT_EQ(p.forms.selected(p.byId("s")), 1);
    EXPECT_FALSE(p.script->submit(p.byId("f"), nullptr));
    EXPECT_NE(p.console.find("stopped"), std::string::npos);
}

TEST(Script, ErrorsAreReportedNotFatal) {
    Page p(R"(<body><script>undefinedFunction();</script><script>console.log('second ran'); location.href = 'next.html';</script>
        <script src=missing.js></script><script type=text/template>not code</script>)");
    EXPECT_NE(p.console.find("error:Uncaught ReferenceError: undefinedFunction is not defined (inline script:1:"), std::string::npos) << p.console;
    EXPECT_NE(p.console.find("log:second ran"), std::string::npos);
    EXPECT_EQ(p.navigated, "https://example.org/dir/next.html");
}

TEST(Script, InsertedScriptsRunAndRunawayIsStopped) {
    Page p(R"(<body><script>
        window.addEventListener('load', () => {
          const s = document.createElement('script');
          s.textContent = 'console.log("inserted ran")';
          document.body.appendChild(s);
        });
        </script>)");
    EXPECT_NE(p.console.find("log:inserted ran"), std::string::npos) << p.console;
    Page q(R"(<body><script>while (true) {}</script><script>console.log('after')</script>)");
    EXPECT_NE(q.console.find("Stopped: the script ran too long"), std::string::npos) << q.console;
    EXPECT_NE(q.console.find("log:after"), std::string::npos);
}

TEST(Script, ModulesPromisesAndThePrelude) {
    Page p(R"(<body><div id=out></div>
        <script type=importmap>{"imports": {"dep": "/vendor/dep.js"}}</script>
        <script type=module>
          import shout, { word } from './mod.js';
          import { dep } from 'dep';
          const parts = await Promise.all([shout(word), Promise.resolve(dep)]);
          document.getElementById('out').textContent = parts.join(' ') + ' ' + (document.currentScript === null);
        </script>
        <script nomodule>console.log('WRONG: nomodule ran')</script>
        <script>
          console.log('classic first');
          const u = new URL('../x/y?a=1#h', 'https://example.org/dir/page.html');
          u.searchParams.append('b', '2');
          console.log(u.href, u.origin);
          const c = new AbortController();
          c.signal.addEventListener('abort', () => console.log('aborted', c.signal.aborted, c.signal.reason.name));
          c.abort();
          const w = document.createTreeWalker(document.body, NodeFilter.SHOW_ELEMENT);
          const tags = []; while (w.nextNode()) tags.push(w.currentNode.tagName);
          console.log(tags.join(','));
          (async () => { await null; console.log('microtask after the script'); })();
          console.log('script end');
        </script>)");
    EXPECT_EQ(p.byId("out")->textContent(), "MODULE mapped true") << p.console;
    EXPECT_EQ(p.console.find("WRONG"), std::string::npos) << p.console;
    EXPECT_NE(p.console.find("log:classic first\nlog:https://example.org/x/y?a=1&b=2#h https://example.org\nlog:aborted true AbortError\n"
                             "log:DIV,SCRIPT,SCRIPT,SCRIPT,SCRIPT\nlog:script end\nlog:microtask after the script\n"), std::string::npos) << p.console;
}

TEST(Script, FetchAndXMLHttpRequest) {
    Page p(R"(<body><script>
        fetch('data.json').then(r => { console.log('status', r.status, r.ok, r.headers.get('Content-Type')); return r.json(); })
          .then(j => console.log('json', j.items.length, j.name));
        fetch('/api', {method: 'POST', body: JSON.stringify({a: 1}), headers: {'Content-Type': 'application/json'}})
          .then(r => r.text()).then(t => console.log('posted', t));
        fetch('/missing').then(r => console.log('missing', r.status, r.ok));
        fetch('https://elsewhere.test/').catch(e => console.log('failed', e.name, e.message));
        const c = new AbortController(); fetch('data.json', {signal: c.signal}).catch(e => console.log('aborted', e.name)); c.abort();
        const x = new XMLHttpRequest();
        x.onload = () => console.log('xhr', x.status, x.response.name, x.readyState);
        x.responseType = 'json';
        x.open('GET', 'data.json'); x.send();
        // crystal-lang.org's logo: its model's points through responseXML.
        const m = new XMLHttpRequest();
        m.onreadystatechange = () => { if (m.readyState === 4) console.log('xml', m.responseXML.getElementsByTagName('p').length, m.responseXML.documentElement.nodeName, m.responseXML === m.responseXML); };
        m.open('GET', 'model.xml'); m.send();
        console.log('xml before', m.responseXML);
        new Response('{"z":9}').json().then(j => console.log('response', j.z));
        new Blob(['ab', new Uint8Array([99])]).text().then(t => console.log('blob', t));
        </script>)");
    p.deliver();
    p.script->tick();
    for (const char* want : {"log:status 200 true application/json\n", "log:json 3 x\n", "log:posted made {\"a\":1}\n", "log:missing 404 false\n",
                             "log:failed TypeError Failed to fetch: unreachable\n", "log:aborted AbortError\n", "log:xhr 200 x 4\n",
                             "log:response 9\n", "log:blob abc\n", "log:xml 2 m true\n", "log:xml before null\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << "\n" << p.console;
    EXPECT_NE(std::find_if(p.fetched.begin(), p.fetched.end(), [](const std::string& f) { return f.starts_with("POST https://example.org/api application/json {\"a\":1} [content-type=application/json;Origin=https://example.org;Referer=https://example.org/dir/page.html;] cookies=yes"); }), p.fetched.end()) << p.fetched[1];
}

TEST(Script, FetchAndXMLHttpRequestHaveABrowsersShape) {
    // github-buttons draws in a shadow root only where "withCredentials" is on
    // XMLHttpRequest's prototype (julialang.org's star button); built-in functions
    // have no "prototype".
    Page p(R"(<body><script>
        const x = new XMLHttpRequest(); x.withCredentials = 1;
        console.log('shape', 'withCredentials' in XMLHttpRequest.prototype, x.withCredentials, Object.keys(x).includes('withCredentials'), 'prototype' in fetch, typeof fetch);
        </script>)");
    p.deliver();
    EXPECT_NE(p.console.find("log:shape true true false false function\n"), std::string::npos) << p.console;
}

// A MutationObserver is kept by what it observes alone: one that's done is let go, with all
// its callback refers to. One that observes again is told in its old place.
TEST(Script, MutationObserversLetGo) {
    Page p(R"(<body><div id=a></div><script>
          const a = document.getElementById('a'), log = [];
          const first = new MutationObserver(() => { log.push('first'); third.disconnect(); });
          class Mine extends MutationObserver {}
          const second = new Mine((r, o) => log.push('second' + r.length + (o === second)));
          const third = new MutationObserver(() => log.push('third'));
          third.observe(a, {childList: true}); second.observe(a, {childList: true}); first.observe(a, {childList: true});
          a.append('x');
          second.disconnect();
          console.log('none', second.takeRecords().length);
          second.disconnect();
          second.observe(a, {childList: true});
          a.append('y');
          for (const bad of [{}, null, MutationObserver.prototype, () => {}])
            try { MutationObserver.prototype.observe.call(bad, a, {childList: true}); console.log('wrong'); } catch (e) { console.log(e.name); }
          let gone, kept;
          (() => {
            const big = {};
            const o = new MutationObserver(() => big); o.observe(a, {attributes: true}); o.disconnect(); gone = new WeakRef(big);
          })();
          (() => {                                              // (a scope of its own: a callback keeps all of its scope)
            const small = {};
            new MutationObserver(() => small).observe(a, {attributes: true}); kept = new WeakRef(small);
          })();
          setTimeout(() => {
            console.log('told', log.join());
            let list; for (let i = 0; i < 150000; i++) list = {i};
          }, 0);
          a.onclick = () => console.log('left', gone.deref() === undefined, kept.deref() !== undefined);
        </script>)");
    p.collected();
    (void)p.script->click(p.byId("a"), 1, 1);
    for (const char* want : {"log:none 0\n", "log:TypeError\nlog:TypeError\nlog:TypeError\nlog:TypeError\n", "log:told first,second1true\n", "log:left true true\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << p.console;
    EXPECT_EQ(p.console.find("wrong"), std::string::npos) << p.console;
}

TEST(Script, CustomElementsShadowRootsAndObservers) {
    Page p(R"(<body><my-early id=early title=t1></my-early><div id=host></div>
        <section id=dsd><template shadowrootmode=open><p id=inside>declarative</p><slot></slot></template><b>light</b></section>
        <script>
          const log = [];
          class MyEarly extends HTMLElement {
            static observedAttributes = ['title'];
            constructor() { super(); log.push('ctor:' + this.id); }
            connectedCallback() { log.push('connected:' + this.id); }
            disconnectedCallback() { log.push('disconnected:' + this.id); }
            attributeChangedCallback(n, o, v) { log.push('attr:' + n + ':' + o + '>' + v); }
          }
          console.log('before', document.getElementById('early') instanceof MyEarly, document.querySelectorAll(':defined').length > 0);
          customElements.whenDefined('my-early').then(c => log.push('whenDefined:' + (c === MyEarly)));
          customElements.define('my-early', MyEarly);
          const early = document.getElementById('early');
          early.title = 't2';
          early.remove();
          document.body.append(early);
          const made = document.createElement('my-early');
          made.id = 'made';
          document.body.appendChild(made);
          console.log(log.join(' '));
          console.log('upgraded', early instanceof MyEarly, early instanceof HTMLElement, made instanceof MyEarly, customElements.get('my-early') === MyEarly);
          try { customElements.define('nodash', class extends HTMLElement {}); } catch (e) { console.log('bad name', e.name); }
          try { new HTMLDivElement(); } catch (e) { console.log('illegal', e.name); }

          const host = document.getElementById('host');
          const root = host.attachShadow({mode: 'open'});
          root.innerHTML = '<span id=s>shadow</span><slot name=x></slot>';
          console.log('shadow', host.shadowRoot === root, root.host === host, root.mode, root.getElementById('s').textContent,
                      document.getElementById('s'), root.querySelector('span').id, root instanceof ShadowRoot, root instanceof DocumentFragment);
          const light = document.createElement('i'); light.slot = 'x'; host.append(light);
          console.log('slot', root.querySelector('slot').assignedNodes().length, light.assignedSlot === root.querySelector('slot'),
                      root.querySelector('span').getRootNode() === root);
          const dsd = document.getElementById('dsd');
          console.log('declarative', dsd.shadowRoot.getElementById('inside').textContent, dsd.shadowRoot.querySelector('slot').assignedElements()[0].tagName);
          try { host.attachShadow({mode: 'open'}); } catch (e) { console.log('twice', e.name); }

          const seen = [];
          const mo = new MutationObserver((records, o) => {
            for (const r of records) seen.push(r.type + ':' + (r.attributeName || '') + ':' + (r.oldValue ?? '') + ':' + r.addedNodes.length + '/' + r.removedNodes.length);
            console.log('observed', seen.join(' '), o === mo);
          });
          mo.observe(document.body, {childList: true, subtree: true, attributes: true, attributeOldValue: true, attributeFilter: ['data-x']});
          const d = document.createElement('div');
          document.body.append(d);
          d.setAttribute('data-x', '1');
          d.setAttribute('data-x', '2');
          d.setAttribute('other', '3');
          d.remove();
          console.log('sync end', seen.length);

          console.log(document.createElement('dialog') instanceof HTMLDialogElement, document.createElement('img') instanceof HTMLImageElement,
                      document.createElement('video') instanceof HTMLMediaElement, document.createElement('foo') instanceof HTMLUnknownElement,
                      document.createElement('article').constructor === HTMLElement, Object.prototype.toString.call(new DocumentFragment()));
          const dlg = document.documentElement.appendChild(document.createElement('dialog')); dlg.showModal(); const was = dlg.open; dlg.close('ok');
          console.log('dialog', was, dlg.open, dlg.returnValue);
          const tpl = document.createElement('template'); tpl.innerHTML = '<b>x</b>';
          console.log('template', tpl.content.firstChild.tagName, tpl.childNodes.length);
          const a = document.createElement('a'); a.href = 'https://h.test:8080/p/q?z=1#f';
          console.log('link', a.host, a.pathname, a.search, a.hash);
          const sc = structuredClone({m: new Map([[1, {d: new Date(0)}]]), arr: [1, [2]], self: null});
          console.log('clone', sc.m.get(1).d.getTime(), sc.arr[1][0]);
          const sheet = new CSSStyleSheet(); sheet.replaceSync('span { color: red }'); root.adoptedStyleSheets = [sheet];
          console.log('adopted', root.adoptedStyleSheets.length);
        </script>)");
    p.script->tick();
    for (const char* want : {
             "log:before false true\n",
             "log:ctor:early attr:title:null>t1 connected:early attr:title:t1>t2 disconnected:early connected:early ctor: connected:made\n",
             "log:upgraded true true true true\n", "log:bad name SyntaxError\n", "log:illegal TypeError\n",
             "log:shadow true true open shadow null s true true\n", "log:slot 1 true true\n", "log:declarative declarative B\n",
             "log:twice NotSupportedError\n", "log:sync end 0\n",
             "log:observed childList:::1/0 attributes:data-x::0/0 attributes:data-x:1:0/0 childList:::0/1 true\n",
             "log:true true true true true [object DocumentFragment]\n", "log:dialog true false ok\n", "log:template B 0\n",
             "log:link h.test:8080 /p/q ?z=1 #f\n", "log:clone 0 2\n", "log:adopted 1\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << "\n" << p.console;
    EXPECT_EQ(p.console.find("error"), std::string::npos) << p.console;
}

// Custom elements made for the page but not in it are upgraded before the call that made
// them returns, as Chromium does: importNode, cloneNode of the page's, innerHTML (shadow
// roots' too) and insertAdjacentHTML on what isn't in the page, createContextualFragment.
// Not a <template>'s contents, nor its copy, nor another document's. (YouTube stamps its
// templates with importNode and sets their properties next: set before the upgrade, they
// hid the setters, and its title and avatar never showed.)
TEST(Script, CustomElementsMadeOutsideThePageUpgraded) {
    Page p(R"(<body><template id=t><div><x-a></x-a></div></template><div id=host></div><x-a id=in></x-a>
        <script>
          class XA extends HTMLElement { set text(v) { this._t = v; this.textContent = 'T:' + v; } get text() { return this._t; } }
          customElements.define('x-a', XA);
          const r = [];
          const is = (n) => n instanceof XA;
          const t = document.getElementById('t');
          r.push(is(t.content.cloneNode(true).querySelector('x-a')));
          const imported = document.importNode(t.content, true).querySelector('x-a');
          r.push(is(imported));
          imported.text = 'zoo';
          r.push(Object.prototype.hasOwnProperty.call(imported, 'text'), imported.textContent);
          const d = document.createElement('div'); d.innerHTML = '<x-a></x-a>'; r.push(is(d.firstChild));
          const sr = document.createElement('div').attachShadow({mode: 'open'}); sr.innerHTML = '<x-a></x-a>'; r.push(is(sr.firstChild));
          r.push(is(document.getElementById('in').cloneNode(false)));
          const tc = document.createElement('template'); tc.innerHTML = '<x-a></x-a>'; r.push(is(tc.content.firstChild));
          r.push(is(document.importNode(tc.content, true).firstChild));
          r.push(is(document.createRange().createContextualFragment('<x-a></x-a>').firstChild));
          const ins = document.createElement('div'); ins.insertAdjacentHTML('beforeend', '<x-a></x-a>'); r.push(is(ins.firstChild));
          r.push(is(new DOMParser().parseFromString('<x-a></x-a>', 'text/html').body.firstChild));
          console.log('made', r.join(' '));
        </script>)");
    p.script->tick();
    EXPECT_NE(p.console.find("log:made false true false T:zoo true true true false true true true false\n"), std::string::npos) << p.console;
    EXPECT_EQ(p.console.find("error"), std::string::npos) << p.console;
}

// Script run in a page that's there: its #do is clicked, which runs what it's given.
void runIn(Page& p, const std::string& js) {
    Node* n = const_cast<Node*>(p.byId("do"));
    std::erase_if(n->attrs, [](const Attribute& a) { return a.name == "js"; });
    n->attrs.push_back({"js", js});
    p.script->click(n, 0, 0);
}

TEST(Script, AClickChangesABoxBeforeItsPageHears) {
    Page p(R"(<body><i id=do onclick="new Function(this.getAttribute('js'))();"></i><form id=f><input type=checkbox id=c><label id=l>all <input type=checkbox id=d></label>
        <input type=radio name=r id=r1 checked><input type=radio name=r id=r2><input type=checkbox id=no disabled></form><script>
        window.$ = (i) => document.getElementById(i);
        for (const i of ['c', 'd', 'r1', 'r2', 'l', 'no'])
            for (const t of ['click', 'input', 'change'])
                $(i).addEventListener(t, (e) => { if (e.target === $(i)) console.log(i, t, $(i).checked); });
        window.cancel = false;
        $('f').addEventListener('click', (e) => { if (window.cancel) e.preventDefault(); });
        $('c').indeterminate = true;
        </script>)");
    const auto click = [&](const char* id) { p.console.clear(); p.script->click(p.byId(id), 0, 0); return p.console; };
    const auto run = [&](const std::string& js) { p.console.clear(); runIn(p, js); return p.console; };
    EXPECT_EQ(click("c"), "log:c click true\nlog:c input true\nlog:c change true\n");
    EXPECT_EQ(run("console.log($('c').indeterminate)"), "log:false\n");
    // A label's click is one on its box as well, and the box's own is one.
    EXPECT_EQ(click("l"), "log:l click undefined\nlog:d click true\nlog:d input true\nlog:d change true\n");
    EXPECT_EQ(click("d"), "log:d click false\nlog:d input false\nlog:d change false\n");
    // A radio button that's chosen already hears of the click only.
    EXPECT_EQ(click("r2"), "log:r2 click true\nlog:r2 input true\nlog:r2 change true\n");
    EXPECT_EQ(click("r2"), "log:r2 click true\n");
    // Cancelled: as it was, and nothing's told of a change.
    EXPECT_EQ(run("window.cancel = true; $('r1').click(); console.log($('r1').checked, $('r2').checked)"), "log:r1 click true\nlog:false true\n");
    EXPECT_FALSE(p.script->click(p.byId("c"), 0, 0));
    EXPECT_TRUE(p.forms.checked(p.byId("c")));
    // By a script, the same.
    EXPECT_EQ(run("window.cancel = false; $('l').click()"), "log:l click undefined\nlog:d click true\nlog:d input true\nlog:d change true\n");
    EXPECT_EQ(run("$('no').click(); console.log($('no').checked)"), "log:false\n");
}

TEST(Script, AScriptsClickDoesWhatOneDoes) {
    Page p(R"(<body><i id=do onclick="new Function(this.getAttribute('js'))();"></i><form id=f><input id=t value=a><button id=b><span id=in>Send</span></button><button type=reset id=again>x</button>
        <label id=pick for=file>Upload</label><input type=file id=file hidden><button type=button id=off disabled><i id=dead>x</i></button></form>
        <a id=a href="/x"><b id=deep>x</b></a><script>
        window.$ = (i) => document.getElementById(i);
        $('f').addEventListener('reset', (e) => { console.log('reset', $('t').value); if (window.keep) e.preventDefault(); });
        </script>)");
    const auto activated = [&](const std::string& js) {
        p.activated.clear();
        runIn(p, js);
        return p.activated.size() == 1 && p.activated[0]->attr("id") ? *p.activated[0]->attr("id") : std::to_string(p.activated.size());
    };
    EXPECT_EQ(activated("$('in').click()"), "b");
    EXPECT_EQ(activated("$('pick').click()"), "file");
    EXPECT_EQ(activated("$('dead').click()"), "0");
    EXPECT_EQ(activated("$('deep').click()"), "a");
    // Sent, as a script saves a file: only a mouse's does anything, unless it's cancelled.
    EXPECT_EQ(activated("$('a').dispatchEvent(new MouseEvent('click', { bubbles: true, cancelable: true }))"), "a");
    EXPECT_EQ(activated("$('a').dispatchEvent(new Event('click', { bubbles: true }))"), "0");
    EXPECT_EQ(activated("$('a').addEventListener('click', (e) => { e.preventDefault(); $('a').click(); }); $('a').dispatchEvent(new MouseEvent('click', { cancelable: true }))"), "0");
    // A reset is told of first, and may be kept from happening.
    EXPECT_EQ(activated("window.keep = true; $('t').value = 'b'; $('again').click(); console.log($('t').value); window.keep = false; $('f').reset(); console.log($('t').value)"), "0");
    EXPECT_EQ(p.console, "log:reset b\nlog:b\nlog:reset b\nlog:a\n");
}

TEST(Script, DoubleClicksAndKeysThatType) {
    Page p(R"(<body><input id=t><p id=x>x</p><script>
        for (const t of ['mousedown', 'click', 'dblclick']) document.getElementById('x').addEventListener(t, (e) => console.log(t, e.detail));
        const say = (e) => console.log(e.type, e.key, e.keyCode, e.charCode);
        document.getElementById('t').addEventListener('keypress', (e) => { say(e); if (e.key === 'n') e.preventDefault(); });
        </script>)");
    Node* x = const_cast<Node*>(p.byId("x"));
    const auto press = [&](float at) {
        p.console.clear();
        p.script->pointerPressed(x, true, at, 10);
        p.script->pointerPressed(x, false, at, 10);
        p.script->click(x, at, 10);
        return p.console;
    };
    EXPECT_EQ(press(10), "log:mousedown 1\nlog:click 1\n");
    EXPECT_EQ(press(11), "log:mousedown 2\nlog:click 2\nlog:dblclick 2\n");
    EXPECT_EQ(press(11), "log:mousedown 3\nlog:click 3\n");
    EXPECT_EQ(press(40), "log:mousedown 1\nlog:click 1\n");   // (elsewhere)
    p.console.clear();
    p.script->click(x, 40, 10);                                // by a key: none
    EXPECT_EQ(p.console, "log:click 0\n");
    Node* t = const_cast<Node*>(p.byId("t"));
    const auto key = [&](const std::string& k, int code, uint32_t held = 0) { p.console.clear(); const bool on = p.script->key(t, true, k, code, held); return p.console + (on ? "" : "no\n"); };
    EXPECT_EQ(key("a", 'A'), "log:keypress a 97 97\n");
    EXPECT_EQ(key("Enter", 13), "log:keypress Enter 13 13\n");
    EXPECT_EQ(key("n", 'N'), "log:keypress n 110 110\nno\n");
    EXPECT_EQ(key("a", 'A', 2), "");                           // Ctrl+A types nothing
    EXPECT_EQ(key("ArrowLeft", 37), "");
    EXPECT_EQ(key("\xE3\x85\x88", 0), "");                    // ㅈ
}

TEST(Script, FieldsHaveWhatTheirTypeCan) {
    Page p(R"(<body><form id=f action=/go><input type=range name=r id=r><input type=range id=r2 min=10 max=20 step=3 value=16><input type=color name=c id=c>
        <input type=date id=d value=2026-02-28><input type=number id=n value=x><select name=s id=s><option disabled selected value=0>pick<option value=1>1</select>
        <fieldset id=fs><input name=in value=1></fieldset><output id=o>5</output><textarea id=ta></textarea></form><script>
        const $ = (i) => document.getElementById(i), set = (i, v) => { $(i).value = v; return $(i).value; };
        console.log($('r').value, $('r2').value, $('c').value, '[' + $('n').value + ']');
        console.log(set('r', 200), set('r', 'x'), set('r2', 18), set('c', '#FFAA00'), set('c', 'red'));
        console.log(['2026-02-29', '2028-02-29', 'x', '2026-13-01'].map((v) => '[' + set('d', v) + ']').join(''));
        for (const [type, v] of [['time', '24:00'], ['time', '09:30'], ['month', '2026-12'], ['month', '2026-13'], ['week', '2026-W05'], ['datetime-local', '2026-12-30 09:30']]) {
            $('d').type = type;
            console.log(type, '[' + set('d', v) + ']');
        }
        set('r2', 13); $('f').reset(); console.log($('r').value, $('r2').value, $('c').value);
        console.log(JSON.stringify(set('ta', 'a\r\nb\rc')), $('fs').type, $('fs').elements.length, $('o').type);
        const i = document.createElement('input'), b = document.createElement('button');
        i.type = 'bogus'; b.type = 'bogus'; i.value = 'kept';
        console.log(i.type, i.getAttribute('type'), b.type, i.cloneNode().value);
        i.type = 'email'; i.value = ' a@b.c '; console.log('[' + i.value + ']');
        $('f').addEventListener('formdata', (e) => e.formData.append('more', '1'));
        console.log([...new FormData($('f'))].map((x) => x.join('=')).join('&'));
        </script>)");
    EXPECT_EQ(p.console, "log:50 16 #000000 []\nlog:100 50 19 #ffaa00 #000000\nlog:[][2028-02-29][][]\n"
                         "log:time []\nlog:time [09:30]\nlog:month [2026-12]\nlog:month []\nlog:week [2026-W05]\nlog:datetime-local [2026-12-30T09:30]\n"
                         "log:50 16 #000000\nlog:\"a\\nb\\nc\" fieldset 1 output\nlog:text bogus submit kept\nlog:[a@b.c]\nlog:r=50&c=#000000&in=1&more=1\n");
    const auto sent = submitForm(p.byId("f"), nullptr, p.forms, "https://example.org/", "utf-8");
    ASSERT_TRUE(sent);
    EXPECT_EQ(sent->url, "https://example.org/go?r=50&c=%23000000&in=1");
}

TEST(Script, APageHearsOfItsErrors) {
    Page p(R"(<body><script>
        const said = [];
        window.onerror = (...a) => { said.push(a.length, a[0], a[1] === location.href, a[2] > 0, a[3] > 0, a[4] && a[4].message); return a[0].includes('dealt'); };
        addEventListener('error', (e) => { said.push(e instanceof ErrorEvent, e.defaultPrevented); if (e.message.includes('twice')) throw new Error('not a loop'); });
        const b = document.body;
        b.addEventListener('q', () => { throw new Error('boom'); });
        b.addEventListener('q', () => said.push('next'));
        b.dispatchEvent(new Event('q'));
        console.log(said.splice(0).join());
        </script><script>throw new TypeError('dealt with');</script><script>console.log(said.splice(0).join()); queueMicrotask(() => { throw 'twice'; });</script>
        <script>console.log(said.splice(0).join());</script><script>syntax error here</script><script>console.log(said.length, said[0]);</script>)");
    p.deliver();
    EXPECT_NE(p.console.find("log:5,Uncaught Error: boom,true,true,true,boom,true,false,next\n"), std::string::npos) << p.console;
    EXPECT_NE(p.console.find("log:5,Uncaught TypeError: dealt with,true,true,true,dealt with,true,true\n"), std::string::npos) << p.console;
    EXPECT_NE(p.console.find("log:5,Uncaught twice,true,false,false,,true,false\n"), std::string::npos) << p.console;
    EXPECT_NE(p.console.find("log:8 5\n"), std::string::npos) << p.console;
}

TEST(Script, StylesAreGivenBackAsBrowsersDo) {
    Page p(R"(<body><div id=d></div><img id=i loading=LAZY decoding=bad><script>
        const d = document.getElementById('d'), s = d.style, i = document.getElementById('i');
        s.color = '#F00'; s.backgroundColor = 'RGBA(1,2,3,.5)'; s.boxShadow = '0 1px 2px #00000080'; s.margin = '0 auto'; s.top = 0; s.zIndex = 0;
        s.backgroundImage = 'url(a#b0c.png)'; s.setProperty('--c', '#F00');
        console.log(s.color, s.backgroundColor, s.boxShadow, s.margin, s.top, s.zIndex, s.backgroundImage, s.getPropertyValue('--c'));
        s.cssText = 'font: italic bold 12px/1.5 "A B", serif; border-radius: 0';
        console.log(s.fontSize, s.fontWeight, s.fontStyle, s.lineHeight, s.fontFamily, s.borderTopLeftRadius);
        s.font = '14px / 2 Arial'; console.log(s.fontSize, s.lineHeight, s.fontFamily, s.fontWeight); s.font = 'menu'; console.log('[' + s.fontSize + ']');
        console.log(i.loading, i.decoding, i.fetchPriority, '[' + d.dir + ']'); d.dir = 'RTL'; d.title = '\u00a0'; d.style = ''; console.log(d.dir, d.outerHTML);
        </script>)");
    EXPECT_EQ(p.console, "log:rgb(255, 0, 0) rgba(1, 2, 3, 0.5) 0 1px 2px rgba(0, 0, 0, 0.5) 0px auto 0px 0 url(a#b0c.png) #F00\n"
                         "log:12px bold italic 1.5 \"A B\", serif 0px\nlog:14px 2 Arial normal\nlog:[]\n"
                         "log:lazy auto auto []\nlog:rtl <div id=\"d\" style=\"\" dir=\"RTL\" title=\"&nbsp;\"></div>\n");
}

TEST(Script, EveryLetterHasItsOtherCase) {
    Page p(R"(<body><script>
        console.log('čőşÿµіա'.toUpperCase(), 'ČŐŞŸІԱ'.toLowerCase(), 'straße ﬁ'.toUpperCase(), 'İ'.toLowerCase().length, 'ΟΔΟΣ ΣΑΣ Σ'.toLowerCase());
        console.log('한글 漢字 \u{10428}'.toUpperCase() === '한글 漢字 \u{10400}', '\ud801x'.toUpperCase() === '\ud801X', 'aZ09'.toUpperCase(), 'aZ09'.toLowerCase());
        </script>)");
    EXPECT_EQ(p.console, "log:ČŐŞŸΜІԱ čőşÿіա STRASSE FI 2 οδος σας σ\nlog:true true AZ09 az09\n");
}

TEST(Script, AListOfRulesIsLive) {
    Page p(R"(<style id=s>.a{top:0} .b{top:1px} .c{top:2px}</style><body><script>
        const list = (r) => Array.from(r, (x) => x.selectorText).join();
        const own = new CSSStyleSheet(); own.replaceSync('.x{top:0} .y{top:0}');
        for (const s of [document.getElementById('s').sheet, own]) {
            const r = s.cssRules, last = r[r.length - 1], said = [];
            s.insertRule('.n{left:0}', 0); said.push(list(r));
            s.deleteRule(1); said.push(list(r), r === s.cssRules);
            console.log(...said, s === own || r[r.length - 1] === last);
        }
        const d = new DOMParser().parseFromString('<a/>', 'text/xml');
        console.log(d.contentType, document.contentType, String(document), Object.prototype.toString.call(d));
        console.log(CSS.supports('color', 'nope'), CSS.supports('color', 'red'), CSS.supports('width', '1px'), CSS.supports('display', 'grid'));
        try { btoa('한'); } catch (e) { console.log(e.name); }
        </script>)");
    EXPECT_EQ(p.console, "log:.n,.a,.b,.c .n,.b,.c true true\nlog:.n,.x,.y .n,.y true true\n"
                         "log:text/xml text/html [object HTMLDocument] [object Document]\nlog:false true true true\nlog:InvalidCharacterError\n");
}

TEST(Script, HandlersRunInTheOrderTheyreGiven) {
    Page p(R"(<body><a id=a onclick="log('attribute');"></a><b id=b></b><script>
        const said = []; window.log = (x) => { said.push(x); };
        const a = document.getElementById('a'), b = document.getElementById('b');
        a.addEventListener('click', () => log('listener'));
        a.click();
        const late = () => log('late');
        b.addEventListener('click', () => { log('first'); b.removeEventListener('click', late); });
        b.onclick = () => log('then');
        b.addEventListener('click', () => log('last'));
        b.addEventListener('click', late);
        b.onclick = () => log('second');
        b.click();
        b.addEventListener('click', (e) => { log('stop'); e.stopImmediatePropagation(); });
        b.addEventListener('click', () => log('never'));
        b.click();
        console.log(said.join(' '));
        const threw = (f) => { try { f(); return 'took it'; } catch (e) { return e.name; } };
        console.log(threw(() => a.classList.add('x y')), threw(() => a.classList.add('')), threw(() => a.setAttribute('1 2', '')), threw(() => a.append(document.body)));
        b.style.width = '5px'; b.style.width = 'bogus'; b.style.height = 'fit-content'; b.style.margin = '1px auto';
        console.log(b.style.cssText);
        </script>)");
    EXPECT_EQ(p.console, "log:attribute listener first second last first second last stop\n"
                         "log:InvalidCharacterError SyntaxError InvalidCharacterError HierarchyRequestError\n"
                         "log:width: 5px; height: fit-content; margin: 1px auto;\n");
}

TEST(Script, AFieldLeftTellsOfItsChange) {
    Page p(R"(<body><input id=a value=1><input id=b><script>
        for (const t of ['input', 'change', 'blur']) document.getElementById('a').addEventListener(t, (e) => console.log(t, e.target.value, e.inputType, e.data));
        </script>)");
    Node *a = const_cast<Node*>(p.byId("a")), *b = const_cast<Node*>(p.byId("b"));
    const auto type = [&](const std::string& now) {
        const std::string was = p.forms.value(a);
        const Typed did = typedInto(was, was.size(), now);
        p.forms.setValue(a, now);
        p.script->typed(a, was, did.type, did.data);
    };
    const auto told = [&] { return std::exchange(p.console, {}); };
    p.script->focusMoved(nullptr, a);
    type("12");
    type("1");
    type("1\xEA\xB0\x80");                 // 가, then 각 in its place
    type("1\xEA\xB0\x81");
    EXPECT_EQ(told(), "log:input 12 insertText 2\nlog:input 1 deleteContentBackward null\nlog:input 1가 insertText 가\nlog:input 1각 insertText 각\n");
    p.script->committed(a);                // Enter
    EXPECT_EQ(told(), "log:change 1각 undefined undefined\n");
    p.script->focusMoved(a, b);            // told already
    EXPECT_EQ(told(), "log:blur 1각 undefined undefined\n");
    p.script->focusMoved(b, a);
    type("1");
    p.script->focusMoved(a, b);
    EXPECT_EQ(told(), "log:input 1 deleteContentBackward null\nlog:change 1 undefined undefined\nlog:blur 1 undefined undefined\n");
    p.script->focusMoved(b, a);
    type("12");
    type("1");                             // as it was: no change
    told();
    p.script->focusMoved(a, b);
    EXPECT_EQ(told(), "log:blur 1 undefined undefined\n");
    EXPECT_STREQ(typedInto("ab", 0, "b").type, "deleteContentForward");
    EXPECT_STREQ(typedInto("ab", 2, "ab\n").type, "insertLineBreak");
}

TEST(Script, AFormWithARequiredFieldEmptyIsntSent) {
    Page p(R"(<body><form id=f><input id=a required><input id=b type=email value=x><input id=s minlength=5 value=abc><button id=go></button><button id=any formnovalidate></button></form>
        <form id=g><input id=own required></form><script>
        window.$ = (i) => document.getElementById(i);
        for (const i of ['a', 'b']) $(i).addEventListener('invalid', () => console.log('invalid', i));
        $('own').addEventListener('invalid', (e) => { e.preventDefault(); console.log('mine'); });
        for (const i of ['f', 'g']) $(i).addEventListener('submit', (e) => console.log('submit', i));
        </script>)");
    const auto send = [&](const char* form, const char* by) {
        p.console.clear();
        p.refused.clear();
        const bool sent = p.script->submit(const_cast<Node*>(p.byId(form)), by ? const_cast<Node*>(p.byId(by)) : nullptr);
        return p.console + p.refused + (sent ? "sent" : "kept");
    };
    EXPECT_EQ(send("f", "go"), "log:invalid a\nlog:invalid b\na: Please fill out this field.kept");
    EXPECT_EQ(send("f", "any"), "log:submit f\nsent");
    p.forms.setValue(p.byId("a"), "me");
    EXPECT_EQ(send("f", "go"), "log:invalid b\nb: Please enter an email address.kept");
    p.forms.setValue(p.byId("b"), "me@example.org");
    EXPECT_EQ(send("f", "go"), "log:submit f\nsent");          // (a length is asked of what's typed only)
    EXPECT_EQ(send("g", nullptr), "log:mine\nkept");          // its page says so itself
}

TEST(Script, Popovers) {
    // notion.com's language menu: <div popover> hidden until shown, by showPopover() or a
    // popovertarget button; :popover-open while it is; Escape puts an auto one away.
    Page p(R"(<body><button id=b popovertarget=p>menu</button><div id=p popover>items</div><script>
        const p = document.getElementById('p'), log = [];
        p.addEventListener('beforetoggle', () => log.push('before'));
        p.addEventListener('toggle', () => log.push('toggle'));
        console.log('hidden', p.matches(':popover-open'), p.popover);
        p.showPopover();
        console.log('shown', p.matches(':popover-open'), log.join(','));
        document.getElementById('b').click();
        console.log('clicked', p.matches(':popover-open'));
        document.getElementById('b').click();
        console.log('again', p.matches(':popover-open'));
        document.dispatchEvent(new KeyboardEvent('keydown', {key: 'Escape'}));
        console.log('escape', p.matches(':popover-open'), p.togglePopover(true), p.matches(':popover-open'));
        let threw = false;
        try { document.body.showPopover(); } catch (e) { threw = e.name; }
        console.log('not one', threw);
        </script>)");
    for (const char* want : {"log:hidden false auto\n", "log:shown true before,toggle\n", "log:clicked false\n", "log:again true\n",
                             "log:escape false true true\n", "log:not one NotSupportedError\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << "\n" << p.console;
}

TEST(Script, ModalDialogs) {
    // nature.com's cookie choice: showModal() puts a dialog in the top layer (:modal, a
    // ::backdrop); Escape cancels it unless the page calls that off; close() ends it.
    Page p(R"(<body><dialog id=d>choose</dialog><dialog id=e>other</dialog><script>
        const d = document.getElementById('d'), e = document.getElementById('e'), log = [];
        d.addEventListener('cancel', () => log.push('cancel'));
        d.addEventListener('close', () => log.push('close'));
        d.showModal();
        console.log('modal', d.open, d.matches(':modal'), e.matches(':modal'), document.querySelectorAll('dialog:modal').length);
        e.show();
        let threw = false;
        try { e.showModal(); } catch (x) { threw = x.name; }
        console.log('already open', threw, e.matches(':modal'));
        document.dispatchEvent(new KeyboardEvent('keydown', {key: 'Escape'}));
        console.log('escape', d.open, d.matches(':modal'), log.join(','));
        d.showModal();
        d.addEventListener('cancel', x => x.preventDefault());
        document.dispatchEvent(new KeyboardEvent('keydown', {key: 'Escape'}));
        console.log('kept', d.open);
        d.close('done');
        console.log('closed', d.open, d.returnValue, d.style.getPropertyPriority('color') === '', getComputedStyle(d).getPropertyPriority('color') === '');
        </script>)");
    for (const char* want : {"log:modal true true false 1\n", "log:already open InvalidStateError false\n", "log:escape false false cancel,close\n",
                             "log:kept true\n", "log:closed false done true true\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << "\n" << p.console;
}

TEST(Script, SocketsFailAndFileApisExist) {
    // aljazeera.com: a GraphQL client that needs a WebSocket, then `instanceof FileList`.
    Page p(R"(<body><script>
        const ws = new WebSocket('wss://example.test/live'), log = [];
        ws.onerror = () => log.push('error');
        ws.addEventListener('close', e => { log.push('close ' + e.code + ' ' + e.wasClean); console.log('ws', log.join(','), ws.readyState === WebSocket.CLOSED); });
        let threw = false;
        try { new WebSocket('ftp://x/'); } catch (e) { threw = e.name; }
        console.log('bad scheme', threw, ws.readyState, ws.url);
        console.log('files', typeof FileList, new DataTransfer().files instanceof FileList, new DataTransfer().files.length);
        const r = new FileReader();
        r.onload = () => console.log('read', r.result, r.readyState);
        r.readAsText(new Blob(['hi there']));
        </script>)");
    p.script->tick();
    for (int i = 0; i < 4; ++i) p.script->tick();
    for (const char* want : {"log:bad scheme SyntaxError 0 wss://example.test/live\n", "log:files function true 0\n", "log:read hi there 2\n",
                             "log:ws error,close 1006 false true\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << "\n" << p.console;
}

TEST(Script, TimeElementAndLocalZone) {
    // arstechnica.com: new Date(timeEl.dateTime); Intl's default zone is the machine's, not UTC.
    Page p(R"(<body><time id=t datetime="2026-11-30T11:31:39-05:00">x</time><script>
        const t = document.getElementById('t');
        console.log('time', t.dateTime, new Date(t.dateTime).getTime() === Date.UTC(2026, 10, 30, 16, 31, 39), t instanceof HTMLTimeElement);
        t.dateTime = '2020-01-01';
        const zone = Intl.DateTimeFormat().resolvedOptions().timeZone;
        console.log('zone', t.getAttribute('datetime'), typeof zone === 'string' && zone.length > 0, new Date().getTimezoneOffset() !== 0 || zone === 'UTC');
        </script>)");
    for (const char* want : {"log:time 2026-11-30T11:31:39-05:00 true true\n", "log:zone 2020-01-01 true true\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << "\n" << p.console;
}

// Text in the order for people: ICU's for ASCII (punctuation, digits, letters whatever
// their case, then lower case first), control characters nothing, options by Intl.Collator.
TEST(Script, TextInOrder) {
    Page p(R"(<body><script>
        const all = []; for (let i = 32; i < 127; i++) all.push(String.fromCharCode(i));
        const icu = " _-,;:!?.'\"()[]{}@*/\\&#%`^+<=>|~$0123456789aAbBcCdDeEfFgGhHiIjJkKlLmMnNoOpPqQrRsStTuUvVwWxXyYzZ";
        const by = (a, b) => a.localeCompare(b);
        console.log('one', all.sort(by).join('') === icu, all.reverse().sort(new Intl.Collator('en').compare).join('') === icu);
        console.log('two', [['a', 'A'], ['aB', 'Ab'], ['ab', 'aB'], ['a b', 'ab'], ['a-b', 'ab'], ['Ab', 'aC'], ['가', '나'], ['a\u0001', 'a'],
                            ['', 'a'], ['a', ''], ['', ''], ['É', 'é'], ['z', '가'], ['item10', 'item9']].map(x => by(...x)).join());
        console.log('three', ['Title', 'src', 'alt', '_x', '$y', 'width'].sort(by).join());
        console.log('four', 'item10'.localeCompare('item9', undefined, { numeric: true }), 'A'.localeCompare('a', 'en', { sensitivity: 'base' }), 'a'.localeCompare('A', 'en'),
                    String('undefined'.localeCompare()));
        </script>)");
    for (const char* want : {"log:one true true\n", "log:two -1,-1,-1,-1,-1,-1,-1,0,-1,1,0,1,-1,-1\n", "log:three _x,$y,alt,src,Title,width\n", "log:four 1 0 -1 0\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << "\n" << p.console;
}

TEST(Script, CryptoAndIntl) {
    Page p(R"(<body><script>
        const a = crypto.getRandomValues(new Uint8Array(32));
        console.log('random', a.some(x => x !== 0), /^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/.test(crypto.randomUUID()));
        const d = Date.UTC(2026, 10, 8, 15, 4, 5);
        console.log(new Intl.NumberFormat('en-US').format(1234567.891), new Intl.NumberFormat('en', {style: 'currency', currency: 'USD'}).format(-3.5),
                    new Intl.NumberFormat('en', {notation: 'compact'}).format(12500), new Intl.NumberFormat('en', {style: 'percent'}).format(0.256));
        console.log(new Intl.DateTimeFormat('en-US', {timeZone: 'UTC'}).format(d), '|',
                    new Intl.DateTimeFormat('en', {timeZone: 'UTC', dateStyle: 'medium'}).format(d), '|',
                    new Intl.DateTimeFormat('en', {timeZone: 'UTC', month: 'long', day: 'numeric', year: 'numeric', hour: 'numeric', minute: '2-digit'}).format(d));
        const rtf = new Intl.RelativeTimeFormat('en', {numeric: 'auto'});
        console.log(rtf.format(-1, 'day'), '|', rtf.format(3, 'hours'), '|', rtf.format(-2, 'month'), '|', new Intl.ListFormat('en').format(['a', 'b', 'c']),
                    '|', new Intl.PluralRules('en', {type: 'ordinal'}).select(22), ['b', 'a', 'C'].sort(new Intl.Collator('en').compare).join(''));
        </script>)");
    for (const char* want : {"log:random true true\n", "log:1,234,567.891 -$3.50 13K 26%\n",
                             "log:11/8/2026 | Nov 8, 2026 | November 8, 2026, 3:04 PM\n", "log:yesterday | in 3 hours | 2 months ago | a, b, and c | two abC\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << "\n" << p.console;
}

TEST(Script, TheScrollingElementIsTheRootInStandardsMode) {
    Page p(R"(<!doctype html><body><script>console.log('se', document.scrollingElement === document.documentElement)</script>)");
    EXPECT_NE(p.console.find("log:se true\n"), std::string::npos) << p.console;
    Page q(R"(<body><script>console.log('se', document.scrollingElement === document.body)</script>)");
    EXPECT_NE(q.console.find("log:se true\n"), std::string::npos) << q.console;
}

TEST(Script, AnInputsListIsItsDatalist) {
    Page p(R"(<body><datalist id=d><option value=a></datalist><input id=i list=d><input id=j list=nope><input id=k><div id=x></div><input id=m list=x>
        <script>const g = id => document.getElementById(id).list;
        console.log('list', g('i') && g('i').id, g('j'), g('k'), g('m'));</script>)");
    EXPECT_NE(p.console.find("log:list d null null null\n"), std::string::npos) << p.console;
}

TEST(Script, RelativeTimesShortAndNarrowAsChromeWritesThem) {
    // eleventy's "1w" badge (narrow) came out "1 wk."; the strings are Chromium's.
    Page p(R"(<body><script>
        const f = (style, numeric) => new Intl.RelativeTimeFormat('en', {style, numeric});
        console.log('rel', [f('narrow').format(-1, 'week'), f('narrow').format(2, 'hours'), f('narrow').format(-3, 'days'), f('narrow').format(1, 'year'),
                            f('short').format(-3, 'quarter'), f('short').format(1, 'quarter'), f('short').format(-2, 'day'),
                            f('narrow', 'auto').format(1, 'week'), f('short', 'auto').format(-1, 'year'), f('long', 'auto').format(0, 'quarter'),
                            f('narrow', 'auto').format(-1, 'day'), f('narrow', 'auto').format(-1, 'hour')].join('|'));
        </script>)");
    EXPECT_NE(p.console.find("log:rel 1w ago|in 2h|3d ago|in 1y|3 qtrs. ago|in 1 qtr.|2 days ago|next wk.|last yr.|this quarter|yesterday|1h ago\n"),
              std::string::npos) << p.console;
}

TEST(Script, IntlInKoreanWhenAskedFor) {
    // A Korean page's own dates, as Chrome writes them (yna.co.kr's "2026.11.28 (토)" came
    // out "(Sat)"). The expected strings are Node's (the same ICU data as Chrome).
    Page p(R"(<body><script>
const d = Date.UTC(2026, 10, 8, 15, 4, 5), z = {timeZone: 'UTC'};
const f = o => new Intl.DateTimeFormat('ko-KR', {...z, ...o}).format(d);
const out = [new Date(d).toLocaleDateString('ko-KR', z), f({weekday: 'short'}), f({year: 'numeric', month: 'long', day: 'numeric', weekday: 'long'}),
  f({year: 'numeric', month: 'numeric', day: 'numeric', weekday: 'short'}), f({month: 'long', day: 'numeric'}), f({year: 'numeric', month: 'numeric'}),
  f({month: 'numeric', day: 'numeric'}), new Date(d).toLocaleTimeString('ko-KR', z), new Date(d).toLocaleString('ko-KR', z), f({hour: 'numeric', minute: '2-digit'}),
  f({hour: 'numeric', minute: '2-digit', hour12: false}), f({dateStyle: 'medium'}), f({dateStyle: 'full'}), f({dateStyle: 'short'}), f({year: 'numeric', month: '2-digit', day: '2-digit'}),
  f({month: 'short'}), f({year: 'numeric'}), f({hour: 'numeric'}), f({timeStyle: 'short'})];
const rtf = new Intl.RelativeTimeFormat('ko', {numeric: 'auto'}), rt2 = new Intl.RelativeTimeFormat('ko');
out.push(rtf.format(-1, 'day'), rt2.format(-3, 'hour'), rt2.format(2, 'month'), rtf.format(0, 'year'), new Intl.DateTimeFormat('ko').resolvedOptions().locale);
console.log(out.join(' | '));
        </script>)");
    const std::string want = "log:2026. 11. 8. | 일 | 2026년 11월 8일 일요일 | 2026. 11. 8. (일) | 11월 8일 | 2026. 11. | 11. 8. | 오후 3:04:05 | "
                             "2026. 11. 8. 오후 3:04:05 | 오후 3:04 | 15:04 | 2026. 11. 8. | 2026년 11월 8일 일요일 | 26. 11. 8. | 2026. 11. 08. | 11월 | "
                             "2026년 | 오후 3시 | 오후 3:04 | 어제 | 3시간 전 | 2개월 후 | 올해 | ko\n";
    EXPECT_NE(p.console.find(want), std::string::npos) << want << "\n" << p.console;
}

TEST(Script, CrossOriginRequestsFollowCors) {
    Page p(R"(<body><script>
        const log = (...a) => console.log(...a);
        fetch('https://api.other.test/open').then(async r => log('open', r.type, await r.text(), r.headers.get('x-shown'), r.headers.get('x-hidden')));
        fetch('https://api.other.test/closed').then(r => log('closed read!'), e => log('closed', e.name));
        fetch('https://api.other.test/rw', {method: 'PUT', headers: {'X-Token': 't'}, body: 'b'}).then(async r => log('rw', await r.text()));
        fetch('https://api.other.test/open', {credentials: 'include'}).then(r => log('star with credentials read!'), e => log('star with credentials', e.name));
        fetch('https://api.other.test/closed', {mode: 'no-cors'}).then(async r => log('opaque', r.type, r.status, (await r.text()).length));
        fetch('data.json').then(r => log('same', r.type, r.headers.get('x-secret')));
        fetch('https://api.other.test/closed', {mode: 'same-origin'}).catch(e => log('same-origin mode', e.name));
        </script>)");
    p.deliver();
    p.deliver();
    for (const char* want : {"log:open cors open data 1 null\n", "log:closed TypeError\n", "log:rw put ok\n", "log:star with credentials TypeError\n",
                             "log:opaque opaque 0 0\n", "log:same basic s\n", "log:same-origin mode TypeError\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << "\n" << p.console;
    const auto sent = [&](const std::string& prefix) {
        return std::find_if(p.fetched.begin(), p.fetched.end(), [&](const std::string& f) { return f.starts_with(prefix); }) != p.fetched.end();
    };
    EXPECT_TRUE(sent("OPTIONS https://api.other.test/rw   [Origin=https://example.org;Access-Control-Request-Method=PUT;Access-Control-Request-Headers=x-token;] cookies=no"));
    EXPECT_TRUE(sent("GET https://api.other.test/open   [Origin=https://example.org;Referer=https://example.org/;] cookies=no"));
    EXPECT_TRUE(sent("GET https://api.other.test/open   [Origin=https://example.org;Referer=https://example.org/;] cookies=yes"));   // credentials: include
    EXPECT_TRUE(sent("GET https://example.org/dir/data.json   [Referer=https://example.org/dir/page.html;] cookies=yes"));
}

TEST(Script, DetailsToggleTellsThePage) {
    Page p(R"(<body><details id=d><summary>s</summary>x</details><script>
        const d = document.getElementById('d');
        d.addEventListener('toggle', () => console.log('toggle', d.open));
        </script>)");
    p.script->toggle(p.byId("d"));
    EXPECT_TRUE(p.byId("d")->attr("open"));
    p.script->toggle(p.byId("d"));
    EXPECT_FALSE(p.byId("d")->attr("open"));
    EXPECT_EQ(p.console, "log:toggle true\nlog:toggle false\n");
}

TEST(Script, SelectsAndOptionsAsPagesBuildThem) {
    Page p(R"(<body><select id=s><option>a</option></select><script>
        const log = (...a) => console.log(...a);
        const s = document.getElementById('s');
        const o = document.createElement('option');
        o.value = 'v2'; o.text = '  Two  '; o.selected = true;
        s.add(o);
        s.add(new Option('Zero', 'v0'), 0);
        log(s.length, s.options[0].text, s.options[2].value, s.options[2].text, s.selectedIndex, o.index, o.selected);
        s.selectedIndex = 0;
        log(o.selected, s.options[0].selected, s.value);
        s.remove(0);
        log(s.length, s.item(0).text, new Image(3, 4).getAttribute('width'), o instanceof HTMLOptionElement);
        </script>)");
    EXPECT_EQ(p.console, "log:3 Zero v2 Two 2 2 true\nlog:false true v0\nlog:2 a 3 true\n");
}

TEST(Script, DocumentsOfAScriptsOwn) {
    Page p(R"(<body><p id=x>page</p><script>
        const log = (...a) => console.log(...a);
        const d = document.implementation.createHTMLDocument('');
        d.body.innerHTML = '<form></form><form></form>';   // what jQuery checks
        log(d.body.childNodes.length, d.title === '', d.documentElement.localName, d.head !== document.head);
        log(document.body.querySelectorAll('form').length, document.getElementById('x').textContent);
        const t = document.implementation.createHTMLDocument('T');
        t.body.innerHTML = '<span id=x>theirs</span>';
        log(t.title, t.getElementById('x').textContent, document.getElementById('x').textContent);
        log(typeof document.implementation.hasFeature, t instanceof Document);
        </script>)");
    EXPECT_EQ(p.console, "log:2 true html true\nlog:0 page\nlog:T theirs page\nlog:function true\n");
}

TEST(Script, StyleSheetsOfElements) {
    // What styled-components does: an empty <style>, its sheet found through
    // document.styleSheets, rules inserted.
    Page p(R"(<head><style id=s></style></head><body><script>
        const log = (...a) => console.log(...a);
        const el = document.getElementById('s');
        const sheet = el.sheet;
        log(sheet === el.sheet, document.styleSheets.length, document.styleSheets[0] === sheet, sheet.ownerNode === el);
        log(sheet.insertRule('.a{color:red}', 0), sheet.insertRule('.b{color:blue}', 1), sheet.cssRules.length, sheet.cssRules[1].cssText);
        sheet.deleteRule(0);
        log(sheet.cssRules.length, sheet.cssRules[0].cssText);
        try { sheet.insertRule('.c{}', 5); } catch (e) { log(e.name); }
        </script>)");
    EXPECT_EQ(p.console, "log:true 1 true true\nlog:0 1 2 .b{color:blue}\nlog:1 .b{color:blue}\nlog:IndexSizeError\n");
    ASSERT_EQ(p.byId("s")->makeRare().adopted_css.size(), 1u);
}

TEST(Script, CssRulesFollowTheirSheet) {
    // The rules are kept from one asking to the next: never when the sheet has changed.
    Page p(R"(<head><style id=s>i{} u{}</style></head><body><script>
        const out = [];
        const el = document.getElementById('s'), sheet = el.sheet;
        const now = s => out.push([...s.cssRules].map(r => r.cssText).join(' ') || '-');
        const held = sheet.cssRules, first = held[0];
        now(sheet);
        out.push(sheet.cssRules === held, sheet.cssRules[0] === first);
        el.textContent = 'b{}'; now(sheet);
        el.textContent = ''; now(sheet);
        sheet.insertRule('.a{}', 0); now(sheet);
        sheet.insertRule('.b{}', 1); now(sheet);
        sheet.insertRule('.c{}', 1); now(sheet);
        const a = sheet.cssRules[0];
        sheet.deleteRule(1); now(sheet);
        sheet.insertRule('.d{}', sheet.cssRules.length); now(sheet);
        out.push(sheet.cssRules[0] === a, held.length);
        sheet.deleteRule(0); now(sheet);
        sheet.insertRule('.a{}', 0); now(sheet);
        sheet.cssRules.length = 1; now(sheet);
        sheet.cssRules.length = 0; now(sheet);
        const made = new CSSStyleSheet(); now(made);
        made.replaceSync('x{}'); now(made);
        made.insertRule('y{}', 1); now(made);
        made.replaceSync('z{}'); now(made);
        console.log(out.join('|'));
        </script>)");
    EXPECT_EQ(p.console, "log:i{} u{}|true|true|b{}|-|.a{}|.a{} .b{}|.a{} .c{} .b{}|.a{} .b{}|.a{} .b{} .d{}|true|3|.b{} .d{}|.a{} .b{} .d{}|"
                         ".a{} .b{} .d{}|.a{} .b{} .d{}|-|x{}|x{} y{}|z{}\n");
}

TEST(Script, InsertedScriptsAreFetchedAndRun) {
    // What bundlers do to load a chunk: a <script src> added later, waited on by load.
    Page p(R"(<body><script>
        const log = (...a) => console.log(...a);
        window.chunkFlag = 1;
        const s = document.createElement('script');
        s.src = 'chunk.js';
        s.onload = () => log('load', window.chunkLoaded);
        document.head.appendChild(s);
        const bad = document.createElement('script');
        bad.src = 'missing.js';
        bad.onerror = () => log('error event');
        document.head.appendChild(bad);
        log('inserted');
        </script>)");
    EXPECT_EQ(p.console, "log:inserted\n");
    p.deliver();
    EXPECT_EQ(p.console, "log:inserted\nlog:chunk ran number\nlog:load true\nlog:error event\n");
}

// Added with async = false, they run in the order they were added, whichever comes first,
// and one that fails doesn't hold up the rest; others run as they come. (Naver search: none
// of its results' scripts started, shared.js having run before the ui.js it needs.)
TEST(Script, AddedScriptsRunInOrderWhenAskedTo) {
    for (const bool framed : {false, true}) {
        auto doc = parseHtml(std::string("<body><iframe></iframe><script>const d = ") + (framed ? "document.querySelector('iframe').contentDocument" : "document") + R"(;
            window.add = (name, order) => {
              const s = d.createElement('script');
              s.async = true;
              if (order === 'attr') { s.async = false; s.setAttribute('async', ''); }
              else if (order) s.async = false;
              s.src = name + '.js';
              s.onload = () => console.log('load ' + name);
              s.onerror = () => console.log('error ' + name);
              d.body.appendChild(s);
            };
            add('a', true); add('bad', true); add('b', true); add('free', false); add('attr', 'attr');</script>)");
        std::string console;
        std::vector<std::pair<std::string, std::function<void(std::optional<std::string>)>>> asked;
        PageScript::Host host;
        host.url = host.base = "https://example.org/";
        host.console = [&](std::string_view, const std::string& text) { console += text + "|"; };
        host.fetch_script = [&](const std::string& url, const std::string&, bool, std::function<void(std::optional<std::string>)> done) {
            asked.emplace_back(url.substr(20), std::move(done));
        };
        PageScript script(*doc, host);
        script.run([](const std::string&) { return std::nullopt; });
        const auto come = [&](const std::string& name) {
            for (size_t i = 0; i < asked.size(); ++i) {
                if (asked[i].first != name + ".js") continue;
                const auto done = std::move(asked[i].second);
                asked.erase(asked.begin() + i);
                // (b adds one more, which has its turn after it.)
                done(name == "bad" ? std::nullopt : std::optional<std::string>("top.console.log('" + name + "');" + (name == "b" ? "top.add('c', true);" : "")));
                return;
            }
            ADD_FAILURE() << name << " wasn't asked for";
        };
        EXPECT_EQ(asked.size(), 5u);   // all at once
        come("b");
        come("bad");
        EXPECT_EQ(console, "") << framed;
        come("free");
        come("attr");
        EXPECT_EQ(console, "free|load free|attr|load attr|") << framed;
        console.clear();
        come("a");
        EXPECT_EQ(console, "a|load a|error bad|b|load b|") << framed;
        console.clear();
        come("c");
        EXPECT_EQ(console, "c|load c|") << framed;
    }
}

TEST(Script, NodesCompareByWhatTheyAre) {
    Page p(R"(<body><div id=a class=x title=t><b>hi</b></div><div title=t class=x><b>hi</b></div><div class=x><b>ho</b></div><script>
        const [a, b, c] = document.querySelectorAll('body > div');
        console.log(a.isEqualNode(b), a.isEqualNode(c), a.isEqualNode(null), a.isSameNode(a), a.isSameNode(b), a.cloneNode(true).isEqualNode(a));
        </script>)");
    EXPECT_EQ(p.console, "log:false false false true false true\n");
}

TEST(Script, UnhandledRejectionsReachThePage) {
    Page p(R"(<body><script>
        console.log(typeof PromiseRejectionEvent, new PromiseRejectionEvent('x', {reason: 1}).reason);
        addEventListener('unhandledrejection', e => { console.log('saw', e.reason, e.promise instanceof Promise); if (e.reason === 'quiet') e.preventDefault(); });
        Promise.reject('quiet');
        Promise.reject('loud');
        </script>)");
    EXPECT_NE(p.console.find("log:function 1\n"), std::string::npos) << p.console;
    EXPECT_NE(p.console.find("log:saw quiet true\n"), std::string::npos) << p.console;
    EXPECT_NE(p.console.find("log:saw loud true\n"), std::string::npos) << p.console;
    EXPECT_EQ(p.console.find("Uncaught (in promise) quiet"), std::string::npos) << p.console;
    EXPECT_NE(p.console.find("Uncaught (in promise) loud"), std::string::npos) << p.console;
}

TEST(Script, ClassListIsAList) {
    Page p(R"(<body class="a b  c"><script>
        const cl = document.body.classList;
        console.log(cl.length, cl[0], cl[2], cl.item(1), Array.from(cl).join('+'), [...cl].length, cl.value);
        </script>)");
    EXPECT_EQ(p.console, "log:3 a c b a+b+c 3 a b  c\n");
}

TEST(Script, StylePropertiesTakeWhatPagesAssign) {
    Page p(R"(<body><div id=d></div><script>
        const s = document.getElementById('d').style;
        s.opacity = 0; s.zIndex = 1; s.cssFloat = 'left'; s.marginRight = '-100%'; s.display = 'block';
        s['width'] = '100%'; s.setProperty('position', 'relative');
        console.log(document.getElementById('d').getAttribute('style'));
        console.log(s.opacity, s.zIndex, s.cssFloat, s.float, s.marginRight);
        </script>)");
    EXPECT_EQ(p.console, "log:opacity: 0; z-index: 1; float: left; margin-right: -100%; display: block; width: 100%; position: relative;\n"
                         "log:0 1 left left -100%\n");
}

TEST(Script, BlobUrls) {
    Page p(R"(<body><script>
        const u = URL.createObjectURL(new Blob(['hello'], {type: 'text/plain'}));
        console.log(u.startsWith('blob:https://example.org/'), u.length > 40);
        fetch(u).then(r => r.text().then(t => console.log('got', t, r.headers.get('content-type'))));
        URL.revokeObjectURL(u);
        fetch(u).catch(e => console.log('revoked', e.name));
        </script>)");
    p.deliver();
    EXPECT_NE(p.console.find("log:true true\n"), std::string::npos) << p.console;
    EXPECT_NE(p.console.find("log:revoked TypeError\n"), std::string::npos) << p.console;
}

TEST(Script, MatchesOnEveryKindOfElement) {
    Page p(R"(<body><svg id=s><circle id=c /></svg><template id=t><p>x</p></template><script>
        const log = (...a) => console.log(...a);
        log(typeof document.body.matches, typeof document.getElementById('c').matches, typeof document.createElementNS('http://www.w3.org/2000/svg', 'g').matches);
        log(typeof document.getElementById('t').content, document.getElementById('t').content && document.getElementById('t').content.childNodes.length);
        log(typeof document.createElement('div').closest, typeof Element.prototype.webkitMatchesSelector, typeof Element.prototype.msMatchesSelector);
        const f = document.createRange().createContextualFragment('<b>1</b><i>2</i>');
        log(f.childNodes.length, f.firstChild.localName, document.createRange().collapsed);
        </script>)");
    EXPECT_EQ(p.console, "log:function function function\nlog:object 1\nlog:function function undefined\nlog:2 b true\n") << p.console;
}

TEST(Script, WindowLoadDoesntPassThroughTheDocument) {
    Page p(R"(<body><script>
        document.addEventListener('load', e => console.log('document saw load', e.target === document), true);
        window.addEventListener('load', e => console.log('window load', e.target === document));
        </script>)");
    EXPECT_EQ(p.console, "log:window load true\n") << p.console;
}

TEST(Script, IntersectionObserversSayWhatsInView) {
    // The fixture puts every element at (10, 20) 300x40, in an 1000x800 view.
    Page p(R"(<body><div id=a></div><script>
        const io = new IntersectionObserver(es => es.forEach(e => console.log('seen', e.target.id, e.isIntersecting)));
        io.observe(document.getElementById('a'));
        </script>)");
    for (int i = 0; i < 3; ++i) p.script->tick();
    EXPECT_NE(p.console.find("log:seen a true\n"), std::string::npos) << p.console;
}

// An IntersectionObserver goes by the layout there is, after the next frame's (scrolling's
// check here as much as its first), not laying the page out again for its targets.
TEST(Script, IntersectionObserversLookAgainByTheLastLayout) {
    auto doc = parseHtml(R"(<body><div id=a></div><script>
        const io = new IntersectionObserver(es => es.forEach(e => console.log('seen', e.target.id, e.isIntersecting)));
        io.observe(document.getElementById('a'));
        </script>)");
    std::string console;
    int forced = 0, laid = 0;
    float y = 20;
    PageScript::Host host;
    host.url = "https://example.org/";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    host.rect = [&forced](const Node*) { ++forced; return std::optional<ElementRect>(ElementRect{10, 20, 300, 40}); };
    host.rect_as_laid_out = [&laid, &y](const Node*) { ++laid; return std::optional<ElementRect>(ElementRect{10, y, 300, 40}); };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 3; ++i) script.tick();
    EXPECT_EQ(console, "seen a true\n");
    y = 5000;   // (moved down since)
    script.scrolled();
    script.tick();
    EXPECT_EQ(console, "seen a true\nseen a false\n");
    EXPECT_GE(laid, 2);
    EXPECT_EQ(forced, 0);
}

// A pattern repeats its picture, under the context's transform and its own (all of them were
// painted black); and a point is in a line's stroke or not.
TEST(Script, CanvasPatternsRepeat) {
    Page p(R"(<body><script>
        const tile = document.createElement('canvas'); tile.width = tile.height = 2;
        const t = tile.getContext('2d'); t.fillStyle = '#f00'; t.fillRect(0, 0, 1, 2); t.fillStyle = '#00f'; t.fillRect(1, 0, 1, 1);
        const c = document.createElement('canvas'); c.width = c.height = 20;
        const x = c.getContext('2d'), at = (px, py) => Array.from(x.getImageData(px, py, 1, 1).data).join();
        const pattern = x.createPattern(tile, 'repeat');
        t.clearRect(0, 0, 2, 2);                                     // (as it was when it was made)
        x.fillStyle = pattern; x.fillRect(0, 0, 10, 10);
        console.log('repeat', at(0, 0), at(1, 0), at(1, 1), at(8, 9), at(9, 8), at(10, 0), x.fillStyle === pattern);
        x.clearRect(0, 0, 20, 20); x.translate(1, 0); x.fillRect(0, 0, 10, 10); x.resetTransform();
        console.log('moved', at(0, 0), at(1, 0), at(2, 0));
        x.clearRect(0, 0, 20, 20); pattern.setTransform({a: 3, d: 3}); x.fillRect(0, 0, 20, 20);
        console.log('scaled', at(1, 1), at(4, 1), at(7, 1));           // (their middles: between them two are mixed)
        x.clearRect(0, 0, 20, 20); t.fillStyle = '#0f0'; t.fillRect(0, 0, 2, 2); x.fillStyle = x.createPattern(tile, 'repeat-x'); x.fillRect(0, 0, 20, 20);
        console.log('across', at(19, 1), at(0, 2));
        x.globalAlpha = .5; x.clearRect(0, 0, 20, 20); x.strokeStyle = x.createPattern(tile, ''); x.lineWidth = 4; x.strokeRect(4, 4, 10, 10);
        console.log('stroke', at(4, 8), at(9, 9));
        for (const bad of [() => x.createPattern(tile, 'twice'), () => x.createPattern({}, 'repeat'), () => new CanvasPattern()])
          try { bad(); console.log('made'); } catch (e) { console.log(e.name); }
        console.log('unloaded', x.createPattern(new Image(), 'repeat'));
        x.beginPath(); x.moveTo(2, 10); x.lineTo(18, 10); x.lineWidth = 4;
        const line = new Path2D(); line.moveTo(2, 3); line.lineTo(18, 3);
        console.log('in stroke', x.isPointInStroke(10, 11), x.isPointInStroke(10, 13), x.isPointInStroke(1, 10), x.isPointInStroke(line, 10, 4), x.isPointInStroke(NaN, 1));
        </script>)");
    for (const char* want : {"log:repeat 255,0,0,255 0,0,255,255 0,0,0,0 255,0,0,255 0,0,255,255 0,0,0,0 true\n", "log:moved 0,0,0,0 255,0,0,255 0,0,255,255\n",
                             "log:scaled 255,0,0,255 0,0,255,255 255,0,0,255\n", "log:across 0,255,0,255 0,0,0,0\n", "log:stroke 0,255,0,128 0,0,0,0\n",
                             "log:SyntaxError\nlog:TypeError\nlog:TypeError\n", "log:unloaded null\n", "log:in stroke true false false true false\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << p.console;
}

// A face a script puts in document.fonts is among the page's sheets, as an @font-face.
TEST(Script, FontsFromScriptsAreThePages) {
    Page p(R"(<body><script>
        const a = new FontFace('My "Font', 'url("f/a.woff2") format("woff2")', {weight: '700'}), b = new FontFace('Bytes', new Uint8Array([1, 2, 3]).buffer);
        console.log(a.status, b.status, document.fonts.size);
        document.fonts.add(a); document.fonts.add(a); document.fonts.add(b);
        console.log('sizes', document.fonts.size, document.fonts.has(a), document.adoptedStyleSheets.length);
        const gone = new FontFace('Gone', 'url(x.woff)'); document.fonts.add(gone); document.fonts.delete(gone);
        try { document.fonts.add({}); } catch (e) { console.log(e.name); }
        document.fonts.load('16px Bytes').then(l => console.log('asked', l[0] === b));
        document.fonts.load('16px Arial').then(l => console.log('system', l.length));
        </script>)");
    for (int i = 0; i < 5; ++i) p.script->tick();
    for (const char* want : {"log:unloaded loaded 0\n", "log:sizes 2 true 0\n", "log:TypeError\n", "log:asked true\n", "log:system 1\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << p.console;
    ASSERT_EQ(p.doc->root()->makeRare().adopted_css.size(), 1u);
    const std::string& css = *p.doc->root()->makeRare().adopted_css[0];
    EXPECT_NE(css.find(R"(@font-face{font-family:"My \22 Font";src:url(")"), std::string::npos) << css;
    EXPECT_NE(css.find(R"(/f/a.woff2") format("woff2");font-style:normal;font-weight:700;)"), std::string::npos) << css;
    EXPECT_NE(css.find(R"(font-family:"Bytes";src:url("data:font/otf;base64,AQID");)"), std::string::npos) << css;
    EXPECT_EQ(css.find("Gone"), std::string::npos) << css;
}

// A page with a pretend layout, for what's looked at after each: elements' boxes by id.
struct LaidOut {
    std::unique_ptr<Document> doc;
    std::string console;
    std::map<std::string, ElementRect> boxes;
    std::optional<ElementRect> clip;
    std::unique_ptr<PageScript> script;
    explicit LaidOut(const char* html, std::map<std::string, ElementRect> at) : doc(parseHtml(html)), boxes(std::move(at)) {
        PageScript::Host host;
        host.url = host.base = "https://example.org/";
        host.console = [this](std::string_view, const std::string& text) { console += text + "\n"; };
        host.rect = [this](const Node* n) -> std::optional<ElementRect> {
            const std::string* id = n->attr("id");
            const auto it = id ? boxes.find(*id) : boxes.end();
            return it == boxes.end() ? std::nullopt : std::optional(it->second);
        };
        host.clip_as_laid_out = [this](const Node*, const Node*) { return clip; };
        script = std::make_unique<PageScript>(*doc, host);
        script->run([](const std::string&) { return std::nullopt; });
        settle();
    }
    void settle() {
        for (int i = 0; i < 4; ++i) {
            script->tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    // Laid out again: what the page had to say of it, by its task alone.
    std::string after() {
        console.clear();
        (void)script->laidOut();
        script->tick();
        return console;
    }
};

TEST(Script, ResizeObserversSayEachNewSize) {
    LaidOut p(R"(<body><div id=a></div><div id=b></div><script>
        const say = es => console.log(es.map(e => e.target.id + e.contentRect.width + 'x' + e.contentRect.height + '/' + e.borderBoxSize[0].inlineSize).join(' '));
        const bad = new ResizeObserver(() => { throw new Error('mine'); }); bad.observe(document.getElementById('b'));
        const ro = new ResizeObserver(say); ro.observe(document.getElementById('a')); ro.observe(document.getElementById('b'));
        document.getElementById('b').onclick = () => { ro.unobserve(document.getElementById('b')); };
        document.getElementById('a').onclick = () => { ro.disconnect(); bad.disconnect(); };
        </script>)", {{"a", {0, 0, 100, 20}}, {"b", {0, 20, 50, 30}}});
    EXPECT_NE(p.console.find("a100x20/100 b50x30/50\n"), std::string::npos) << p.console;
    EXPECT_EQ(p.after(), "");                    // (as it was)
    p.boxes["a"] = {0, 5, 200, 20};
    EXPECT_EQ(p.after(), "a200x20/200\n");
    p.boxes["a"] = {0, 9, 200, 20};              // (elsewhere, the same size)
    EXPECT_EQ(p.after(), "");
    p.boxes["a"] = {0, 0, 400, 40, 0, 0, 200, 20};   // (shown at twice its size by a transform)
    EXPECT_EQ(p.after(), "");
    p.boxes["b"] = {0, 0, 60, 30};               // (one that throws keeps none of the others from theirs)
    EXPECT_NE(p.after().find("b60x30/60\n"), std::string::npos) << p.console;
    p.boxes.erase("a");                          // (no longer shown)
    EXPECT_EQ(p.after(), "a0x0/0\n");
    EXPECT_TRUE(p.script->laidOut());
}

TEST(Script, IntersectionObserversGoByTheirThresholds) {
    LaidOut p(R"(<body><div id=box><div id=a></div></div><div id=out></div><script>
        const a = document.getElementById('a'), box = document.getElementById('box');
        const say = n => es => es.forEach(e => console.log(n, e.target.id, e.isIntersecting, e.intersectionRatio.toFixed(2)));
        const parts = new IntersectionObserver(say('parts'), {threshold: [1, 0, .5]}); parts.observe(a);
        const inbox = new IntersectionObserver(say('inbox'), {root: box, rootMargin: '10% 0px'}); inbox.observe(a); inbox.observe(document.getElementById('out'));
        console.log(parts.thresholds.join(), Object.isFrozen(parts.thresholds), inbox.rootMargin, inbox.root === box, parts.root);
        for (const o of [{threshold: 2}, {rootMargin: '1em'}, {root: 5}, {threshold: 'x'}])
          try { new IntersectionObserver(() => {}, o); console.log('made'); } catch (e) { console.log(e.name); }
        </script>)", {{"box", {0, 0, 100, 100}}, {"a", {0, 0, 100, 100}}, {"out", {0, 0, 10, 10}}});
    for (const char* want : {"0,0.5,1 true 10% 0px 10% 0px true null\nRangeError\nSyntaxError\nTypeError\nTypeError\n", "parts a true 1.00\n", "inbox a true 1.00\n", "inbox out false 0.00\n"})
        EXPECT_NE(p.console.find(want), std::string::npos) << want << p.console;
    p.boxes["a"] = {0, 20, 100, 100};            // (all of it in the window still; past the box's margin by a tenth)
    EXPECT_EQ(p.after(), "");
    p.boxes["a"] = {0, 110, 100, 100};           // touching the box with its margin
    EXPECT_EQ(p.after(), "");
    p.boxes["a"] = {0, 111, 100, 100};
    EXPECT_EQ(p.after(), "inbox a false 0.00\n");
    p.clip = ElementRect{0, 100, 100, 71};       // cut off by something it's in
    EXPECT_EQ(p.after(), "parts a true 0.60\n");
    p.clip = ElementRect{0, 100, 100, 41};
    EXPECT_EQ(p.after(), "parts a true 0.30\n");
    p.clip = ElementRect{0, 0, 100, 41};
    EXPECT_EQ(p.after(), "parts a false 0.00\n");
}

TEST(Script, DOMParserMakesDocumentsOfItsOwn) {
    Page p(R"(<body><p id=x>page</p><script>
        const d = new DOMParser().parseFromString('<title>T</title><p id=x>parsed<script>console.log("ran!")<\/script>', 'text/html');
        console.log(d.title, d.getElementById('x').textContent, document.getElementById('x').textContent, d instanceof Document);
        const svg = new DOMParser().parseFromString('<svg xmlns="http://www.w3.org/2000/svg"><circle r="1"/></svg>', 'image/svg+xml');
        console.log(svg.querySelector('circle') !== null, new XMLSerializer().serializeToString(document.getElementById('x')));
        </script>)");
    EXPECT_EQ(p.console, "log:T parsedconsole.log(\"ran!\") page true\nlog:true <p xmlns=\"http://www.w3.org/1999/xhtml\" id=\"x\">page</p>\n") << p.console;   // its script is text, not run
}

TEST(Script, FormMembersStayWithTheControls) {
    Page p(R"(<body><div id=d></div><form id=f><input id=i value=v><select id=s><option>a</select></form><script>
        const log = (...a) => console.log(...a);
        class XPicker extends HTMLElement { constructor() { super(); this.options = [1, 2]; this.type = 'fancy'; this.form = 'mine'; } }
        customElements.define('x-picker', XPicker);
        const x = document.createElement('x-picker');
        log(x.options.length, x.type, x.form, 'value' in document.getElementById('d'));
        log(document.getElementById('i').value, document.getElementById('i').form.id, document.getElementById('s').options.length, typeof document.getElementById('f').submit);
        const d = document.getElementById('d');
        d.insertAdjacentElement('beforeend', document.createElement('span'));
        d.insertAdjacentText('afterbegin', 'hi');
        log(d.innerHTML);
        </script>)");
    EXPECT_EQ(p.console, "log:2 fancy mine false\nlog:v f 1 function\nlog:hi<span></span>\n") << p.console;
}

TEST(Script, ListsAreNodeLists) {
    Page p(R"(<body><b></b><b></b><script>
        const l = document.querySelectorAll('b');
        if (!NodeList.prototype.myEach) NodeList.prototype.myEach = function (f) { for (let i = 0; i < this.length; i++) f(this[i]); };
        let n = 0; l.myEach(() => n++);
        console.log(l instanceof NodeList, document.body.children instanceof HTMLCollection, Array.isArray(l), n, l.item(1) === l[1]);
        </script>)");
    EXPECT_EQ(p.console, "log:true true false 2 true\n") << p.console;
}

TEST(Script, AListOfElementsIsNoArray) {
    // OneTrust's cookie banner (Netflix and very many others): what it appends is taken for
    // an array only if it is one, and that way never worked.
    Page p(R"(<body id=b class=c><p></p><p></p><div></div><script>
        const put = (to, e) => {
            if (Array.isArray(e)) return document.querySelector(to).appendChild(e[0]);
            for (let t = 0; t < e.length; t++) to.appendChild(e[t]);
        };
        const to = document.querySelector('div'), all = document.querySelectorAll('p');
        put(to, all);
        const kids = document.body.children, attrs = document.body.attributes;
        console.log(to.children.length, [all, kids, attrs].some(Array.isArray), [].concat(all).length, JSON.stringify(all)[0],
                    Object.prototype.toString.call(all) !== '[object Array]', Array.isArray([...all]), Array.isArray(Array.from(kids)),
                    Array.isArray(Array.prototype.map.call(all, e => e)), Array.prototype.slice.call(all).concat([1]).length);
        </script>)");
    EXPECT_EQ(p.console, "log:2 false 1 { true true true true 3\n") << p.console;
}

TEST(Script, AListOfElementsIsNoInstanceOfArray) {
    // YouTube's: a list that's an Array is taken as it is, and any other copied into one.
    Page p(R"(<body id=b class=c><p></p><script>
        const copied = x => x instanceof Array ? x : Array.from(x);
        const lists = [document.querySelectorAll('p'), document.body.children, document.body.attributes];
        let n = 0;
        for (let i = 0; i < 300; i++) for (const l of lists) n += l instanceof Array;   // (the quick way as well)
        console.log(n, [].concat(copied(document.body.attributes)).map(a => a.name).join(), lists.some(l => Array[Symbol.hasInstance](l)),
                    lists.some(l => Array.prototype.isPrototypeOf(l)), lists[0] instanceof NodeList, lists.every(l => l instanceof Object),
                    [] instanceof Array, [...lists[0]] instanceof Array);
        </script>)");
    EXPECT_EQ(p.console, "log:0 id,class false false true true true true\n") << p.console;
}

TEST(Script, EveryCharacterDataInterfaceIsThere) {
    // The webcomponents polyfill patches all four without checking they exist.
    Page p(R"(<body><script>
        const r = ["Text", "Comment", "CDATASection", "ProcessingInstruction"].map(n => typeof window[n].prototype.__proto__);
        console.log(r.join(), Object.getPrototypeOf(CDATASection.prototype) === Text.prototype);
        </script>)");
    EXPECT_EQ(p.console, "log:object,object,object,object true\n") << p.console;
}

TEST(Script, ClonedTemplatesKeepTheirContents) {
    // The webcomponents loader's test: fail it and the page swaps in the whole polyfill.
    Page p(R"(<body><template id=t><i>x</i></template><script>
        const t = document.createElement('template'), t2 = document.createElement('template');
        t2.content.appendChild(document.createElement('div'));
        t.content.appendChild(t2);
        const c = t.cloneNode(true);
        const parsed = document.getElementById('t').cloneNode(true);
        console.log(c.content.childNodes.length, c.content.firstChild.content.childNodes.length,
                    t.cloneNode(false).content.childNodes.length, parsed.content.firstChild.localName);
        </script>)");
    EXPECT_EQ(p.console, "log:1 1 0 i\n") << p.console;
}

TEST(Script, CollectionsFindItemsByIdOrName) {
    Page p(R"(<body><form><input name=q><input id=go name=x></form><script>
        const els = document.forms[0].elements, kids = document.body.children;
        console.log(els.namedItem('q').name, els.namedItem('go').name, els.namedItem('x').id, els.namedItem('nope'),
                    kids.namedItem('go'), els.item(5), els.item(0) === els[0]);
        </script>)");
    EXPECT_EQ(p.console, "log:q x go null null null true\n") << p.console;
}

TEST(Script, TextNodesAreNotParents) {
    // Reddit's observer asks for querySelectorAll, then calls matches().
    Page p(R"(<body><p>hi</p><script>
        const t = document.querySelector('p').firstChild, f = document.createDocumentFragment();
        console.log(typeof t.querySelectorAll, typeof t.children, typeof f.querySelectorAll, typeof f.getElementsByTagName,
                    typeof document.querySelectorAll, typeof document.body.children, typeof t.remove);
        </script>)");
    EXPECT_EQ(p.console, "log:undefined undefined function undefined function object function\n") << p.console;
}

TEST(Script, AnimateKeepsItsTime) {
    // (The first outlasts the second by far: on a busy computer, 10 ms weren't enough to see it running.)
    Page p(R"(<body><div id=d></div><button id=b></button><script>
        const d = document.getElementById('d');
        const a = d.animate([{ opacity: 0 }, { opacity: 0.5 }], { duration: 400, fill: 'forwards' });
        d.tabIndex = 3;
        console.log(a instanceof Animation, a.playState, d.getAttribute('tabindex'), d.tabIndex, document.getElementById('b').tabIndex, d.getAnimations().length, document.getAnimations()[0] === a);
        const b = d.animate({ width: ['1px', '2px', '5px'], easing: 'ease-in' }, { duration: 1000, delay: 100, iterations: 2, direction: 'alternate' });
        console.log(JSON.stringify(b.effect.getKeyframes().map((k) => [k.computedOffset, k.width, k.easing])), b.effect.getComputedTiming().endTime);
        b.pause(); b.currentTime = 1350;
        console.log(b.playState, b.currentTime, b.effect.getComputedTiming().progress, b.effect.getComputedTiming().currentIteration);
        b.oncancel = () => console.log('cancelled'); b.finished.catch((e) => console.log(e.name)); b.cancel();
        const c = d.animate({ opacity: 1 }, { duration: 30, fill: 'both' }); c.onfinish = (e) => console.log('second', a.playState, e.currentTime);
        a.onfinish = () => { a.onfinish = null; console.log('first', a.playState, a.currentTime); a.reverse(); console.log(a.playState, a.playbackRate); a.finish(); console.log(a.currentTime);
          const e = d.animate({ left: ['0px', '9px'] }, 1e6); e.finish(); e.finished.then((x) => console.log('last', x === e, d.getAnimations().includes(e))); };
        for (const bad of [() => d.animate({ left: ['0px', '1px'] }, { duration: -1 }), () => d.animate([{ offset: 0.5 }, { offset: 0.2 }], 1), () => d.animate({}, { duration: 1, iterations: Infinity }).finish()])
          try { bad(); console.log('no'); } catch (e) { console.log(e.name); }
        </script>)");
    for (int i = 0; i < 600 && p.console.find("last") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        p.script->tick();
    }
    EXPECT_EQ(p.console, "log:true running 3 3 0 1 true\nlog:[[0,\"1px\",\"ease-in\"],[0.5,\"2px\",\"ease-in\"],[1,\"5px\",\"ease-in\"]] 2100\nlog:paused 1350 0.75 1\n"
                         "log:TypeError\nlog:TypeError\nlog:InvalidStateError\nlog:AbortError\nlog:cancelled\nlog:second running 30\nlog:first finished 400\nlog:running -1\nlog:0\nlog:last true false\n") << p.console;
}

TEST(Script, ConstraintValidation) {
    Page p(R"(<body><form><input id=a required><input id=e type=email value="x"><input id=n type=number min=2 value=1>
        <input id=p pattern="[a-z]+" value="abc"></form><script>
        const $ = (id) => document.getElementById(id);
        let invalid = 0;
        $('a').addEventListener('invalid', () => invalid++);
        const before = [$('a').validity.valueMissing, $('e').validity.typeMismatch, $('n').validity.rangeUnderflow, $('p').validity.valid];
        const formOk = document.forms[0].checkValidity();
        $('p').setCustomValidity('nope');
        class X extends HTMLElement { static formAssociated = true; constructor() { super(); this.i = this.attachInternals(); } }
        customElements.define('x-field', X);
        const x = new X();
        x.i.setValidity({ customError: true }, 'bad');
        console.log(before.join(), formOk, invalid, $('p').validity.customError, $('p').validationMessage,
                    $('a').validationMessage, x.i.validity.valid, x.i.validationMessage, typeof x.i.setFormValue);
        </script>)");
    EXPECT_EQ(p.console, "log:true,true,true,true false 1 true nope Please fill out this field. false bad function\n") << p.console;
}

TEST(Script, ConstructedSheetsListTheirRules) {
    Page p(R"(<body><script>
        const s = new CSSStyleSheet();
        s.replaceSync('/* c */ a { color: red } @media (min-width: 1px) { b { x: "}" } } @import url(x.css);');
        console.log(s.cssRules.length, s.cssRules[0].cssText, s.cssRules[2].cssText);
        </script>)");
    EXPECT_EQ(p.console, "log:3 a { color: red } @import url(x.css);\n") << p.console;
}

TEST(Script, OldPageApisYouTubeAndNasaUse) {
    Page p(R"(<body><button id=b>x</button><script>
        const e = document.createEvent('CustomEvent');
        e.initCustomEvent('hi', true, false, { n: 1 });
        let seen = '';
        document.body.addEventListener('hi', (ev) => { seen = ev.type + ev.detail.n + (window.event === ev); });
        document.body.dispatchEvent(e);
        const nav = performance.getEntriesByType('navigation')[0];
        console.log(seen, window.event === undefined, typeof nav.responseStart, performance.timing.navigationStart > 0,
                    window instanceof Window, window instanceof EventTarget, escape('a bé中'), unescape('%u4E2D%41'));
        </script>)");
    EXPECT_EQ(p.console, "log:hi1true true number true true true a%20b%E9%u4E2D 中A\n") << p.console;
}

TEST(Script, AttributesByNameAndALiveDataset) {
    Page p(R"(<body><div id=d data-user-id=7 title=t></div><script>
        const d = document.getElementById('d');
        const before = [d.attributes.title.value, d.attributes.getNamedItem('id').nodeType, d.attributes.item(9), d.dataset.userId];
        d.dataset.fooBar = 'x';
        delete d.dataset.userId;
        console.log(before.join(), d.getAttribute('data-foo-bar'), d.hasAttribute('data-user-id'), Object.keys(d.dataset).join(),
                    'onsubmit' in window, window.onsubmit);
        </script>)");
    EXPECT_EQ(p.console, "log:t,2,,7 x false fooBar true null\n") << p.console;
}

TEST(Script, MessageChannelDeliversAsATask) {
    Page p(R"(<body><script>
        const c = new MessageChannel();
        const got = [];
        c.port2.onmessage = (e) => { got.push(e.data.n); if (got.length === 2) console.log(got.join(), e instanceof MessageEvent); };
        c.port1.postMessage({ n: 1 });
        c.port1.postMessage({ n: 2 });
        console.log('sync', got.length);
        </script>)");
    for (int i = 0; i < 40 && p.script->busy(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        p.script->tick();
    }
    EXPECT_EQ(p.console, "log:sync 0\nlog:1,2 true\n") << p.console;
}

// Timers that fell due while something else ran go before a message posted since: what
// each asks for by a message (React's drawing) is done once for all of them. And a message
// posted before a timer is due still goes first.
TEST(Script, TimersDueBeforeAMessageRunBeforeIt) {
    Page p(R"(<body><script>
        const c = new MessageChannel(), got = [];
        const spin = (ms) => { const end = performance.now() + ms; while (performance.now() < end); };
        let asked = false, draws = 0;
        const ask = (n) => { got.push(n); if (!asked) { asked = true; c.port1.postMessage(0); } };
        c.port2.onmessage = () => { asked = false; got.push('draw'); if (++draws === 2) console.log(got.join()); };
        // (Long enough off that the message is posted first, on a busy machine too.)
        for (let n = 1; n <= 8; n++) setTimeout(() => ask(n), 100 + n);
        c.port1.postMessage(0);
        spin(150);
        </script>)");
    for (int i = 0; i < 100 && p.script->busy(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        p.script->tick();
    }
    EXPECT_EQ(p.console, "log:draw,1,2,3,4,5,6,7,8,draw\n") << p.console;
}

TEST(Script, NodeConstantsAndCustomElementsMadeInsideAnUpgrade) {
    // ShadyDOM reads Node.DOCUMENT_FRAGMENT_NODE; Polymer's constructors make other elements.
    Page p(R"(<body><x-outer></x-outer><script>
        class Inner extends HTMLElement {}
        customElements.define('x-inner', Inner);
        class Outer extends HTMLElement { constructor() { super(); this.made = new Inner(); } }
        customElements.define('x-outer', Outer);
        const o = document.querySelector('x-outer');
        console.log(Node.DOCUMENT_FRAGMENT_NODE, Node.DOCUMENT_POSITION_CONTAINED_BY, document.body.ATTRIBUTE_NODE,
                    o instanceof Outer, o.made instanceof Inner);
        </script>)");
    EXPECT_EQ(p.console, "log:11 16 2 true true\n") << p.console;
}

TEST(Script, PostMessageToItselfArrivesAsATask) {
    Page p(R"(<body><script>
        const got = [];
        window.addEventListener('message', (e) => { got.push(e.data.k + ':' + (e.source === window) + ':' + e.origin); });
        window.onmessage = (e) => { if (got.length === 1) console.log(got.join(), 'onmessage too'); };
        window.postMessage({ k: 'v' }, '*');
        window.postMessage({ k: 'nope' }, 'https://elsewhere.example');
        console.log('sync', got.length);
        </script>)");
    for (int i = 0; i < 40 && p.script->busy(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        p.script->tick();
    }
    EXPECT_EQ(p.console, "log:sync 0\nlog:v:true:https://example.org onmessage too\n") << p.console;
}

TEST(Script, InnerTextIsTheTextAsShown) {
    Page p(R"(<body><div id=d>  Hello
        <b>big</b>   world<script>var x = 1;</script><style>p{}</style><p>para</p><span hidden>no</span>a<br>b<ul><li>one</li><li>two</li></ul></div>
        <script>console.log(JSON.stringify(document.getElementById('d').innerText));</script>)");
    EXPECT_EQ(p.console, "log:\"Hello big world\\n\\npara\\n\\na\\nb\\none\\ntwo\"\n") << p.console;
}

TEST(Script, DocumentFontsAnswersAtOnce) {
    Page p(R"(<body><script>
        document.fonts.load("italic 700 16px 'Source Sans', serif", 'BESbswy').then(fs => {
          const f = new FontFace('X', 'url(/api)', { weight: '700' });
          document.fonts.add(f);
          f.load().then(g => console.log(fs.length, fs[0].family, document.fonts.check('16px X'), document.fonts.size, g === f, g.status));
        });
        </script>)");
    for (int i = 0; i < 40 && p.script->busy(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        p.deliver();
        p.script->tick();
    }
    EXPECT_EQ(p.console, "log:1 Source Sans true 1 true loaded\n") << p.console;
}

TEST(Script, MoreReflectedAttributes) {
    Page p(R"(<head><link rel=alternate hreflang=en-GB href=/uk><link id=l rel=stylesheet href=x.css crossorigin></head><body><script>
        const alt = document.querySelector('[hreflang]');
        const l = document.getElementById('l');
        l.referrerPolicy = 'no-referrer';
        console.log(alt.hreflang.split('-')[1], l.crossOrigin, l.getAttribute('referrerpolicy'), document.body.crossOrigin, alt.media === '');
        </script>)");
    EXPECT_EQ(p.console, "log:GB anonymous no-referrer undefined true\n") << p.console;   // <body> has no crossOrigin
}

TEST(Script, Canvas2dDrawsPixels) {
    Page p(R"(<body><canvas id=c width=20 height=10></canvas><script>
        const c = document.getElementById('c'), x = c.getContext('2d');
        x.fillStyle = '#ff0000';
        x.fillRect(0, 0, 10, 10);
        x.save(); x.translate(10, 0); x.fillStyle = 'rgb(0, 0, 255)'; x.beginPath(); x.rect(0, 0, 10, 10); x.fill(); x.restore();
        x.clearRect(0, 0, 2, 2);
        const px = (X, Y) => Array.from(x.getImageData(X, Y, 1, 1).data).join(',');
        const g = x.createLinearGradient(0, 0, 20, 0); g.addColorStop(0, 'black'); g.addColorStop(1, 'white');
        const img = x.createImageData(1, 1); img.data.set([1, 2, 3, 255]); x.putImageData(img, 19, 9);
        const p2 = new Path2D('M0 0 L4 0 L4 4 Z');
        console.log(px(5, 5), px(15, 5), px(0, 0), px(19, 9), c.toDataURL().slice(0, 22), x.isPointInPath(p2, 3, 1), x.isPointInPath(p2, 1, 3),
                    c.getContext('2d') === x, c.getContext('webgl'), x.measureText('ab').width > 0, c.width, c.height);
        </script>)");
    EXPECT_EQ(p.console, "log:255,0,0,255 0,0,255,255 0,0,0,0 1,2,3,255 data:image/png;base64, true false true null true 20 10\n") << p.console;
}

// A canvas's gradient mixes colour and opacity apart (HTML's rule): from red to a blue that
// can't be seen, it's purple on the way. The numbers are Chromium's, near enough.
TEST(Script, CanvasGradientsMixColourAndOpacityApart) {
    Page p(R"(<body><canvas id=c width=100 height=10></canvas><script>
        const x = document.getElementById('c').getContext('2d');
        const g = x.createLinearGradient(0, 0, 100, 0); g.addColorStop(0, '#f00'); g.addColorStop(1, 'rgba(0,0,255,0)');
        x.fillStyle = g; x.fillRect(0, 0, 100, 10);
        const near = (X, want) => Array.from(x.getImageData(X, 5, 1, 1).data).every((v, i) => Math.abs(v - want[i]) <= 4);
        console.log(near(25, [189, 0, 64, 190]), near(50, [128, 0, 130, 126]), near(75, [62, 0, 193, 62]));
        </script>)");
    EXPECT_EQ(p.console, "log:true true true\n") << p.console;
}

// A canvas drawn on is no change to any element: the page is drawn again, not laid out.
TEST(Script, CanvasDrawnChangesNoElement) {
    Page p(R"(<body><canvas id=c width=20 height=10></canvas><p id=t>text</p><script>
        const c = document.getElementById('c'), x = c.getContext('2d');
        const steps = [() => x.fillRect(0, 0, 5, 5), () => { x.fillRect(5, 0, 5, 5); document.getElementById('t').className = 'on'; }, () => { c.width = 30; }, () => {}];
        const next = () => { steps.shift()(); if (steps.length) requestAnimationFrame(next); };
        requestAnimationFrame(next);
        </script>)");
    std::vector<const Node*> styles, attributes;
    const auto settle = [&] {
        (void)p.script->takeDirty();
        (void)p.script->takeCanvasDrawn();
        (void)p.script->takeChanges(styles, attributes);
    };
    settle();
    std::string seen;
    for (int i = 0; i < 40 && p.script->busy(); ++i) {
        p.script->tick();
        if (!p.script->dirty()) continue;
        seen += p.script->changedElements() ? "element" : "none";
        seen += p.script->takeCanvasDrawn() ? "+canvas " : " ";
        settle();
    }
    EXPECT_TRUE(seen.starts_with("none+canvas element+canvas element")) << seen;   // (its size is an attribute)
}

// Its PNG is deflated (a few KB, not 4 bytes a pixel) and reads back as the same pixels,
// whichever filter each row took.
TEST(Script, CanvasPngDeflatedReadsBack) {
    Page p(R"(<body><canvas id=c width=300 height=150></canvas><script>
        const c = document.getElementById('c'), x = c.getContext('2d');
        x.fillStyle = '#f60'; x.fillRect(125, 1, 62, 20);
        const g = x.createLinearGradient(0, 0, 300, 150); g.addColorStop(0, 'black'); g.addColorStop(1, 'rgba(0,128,255,0.5)');
        x.fillStyle = g; x.fillRect(0, 40, 300, 60);
        x.font = '17px Arial'; x.fillStyle = 'red'; x.fillText('kakao-web-player', 10, 120);
        const img = x.createImageData(40, 20);
        for (let i = 0; i < img.data.length; ++i) img.data[i] = (i * 7919 + (i >> 5) * 31) & 255;
        x.putImageData(img, 250, 120);
        const d = x.getImageData(0, 0, 300, 150).data;
        let sum = 0; for (let i = 0; i < d.length; ++i) sum = (sum * 31 + d[i]) >>> 0;
        console.log(sum, c.toDataURL());
        </script>)");
    const std::string& log = p.console;
    const size_t at = log.find("data:image/png;base64,");
    ASSERT_NE(at, std::string::npos) << log.substr(0, 200);
    const uint32_t want = static_cast<uint32_t>(std::stoul(log.substr(4, at - 5)));
    std::string b64 = log.substr(at + 22);
    while (!b64.empty() && (b64.back() == '\n' || b64.back() == '=')) b64.pop_back();
    EXPECT_LT(b64.size(), 40000u);   // (stored, it was 240 KB)
    std::string png;
    uint32_t acc = 0;
    int bits = 0;
    for (char ch : b64) {
        const char* const table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        acc = (acc << 6) | static_cast<uint32_t>(std::strchr(table, ch) - table);
        if ((bits += 6) >= 8) png += static_cast<char>((acc >> (bits -= 8)) & 0xFF);
    }
    ASSERT_EQ(png.substr(0, 8), std::string("\x89PNG\r\n\x1a\n", 8));
    const auto be32 = [&](size_t i) { return (uint32_t(uint8_t(png[i])) << 24) | (uint32_t(uint8_t(png[i + 1])) << 16) | (uint32_t(uint8_t(png[i + 2])) << 8) | uint8_t(png[i + 3]); };
    std::string idat;
    uint32_t w = 0, h = 0;
    for (size_t i = 8; i + 12 <= png.size();) {
        const uint32_t len = be32(i);
        const std::string type = png.substr(i + 4, 4), data = png.substr(i + 8, len);
        const std::string body = png.substr(i + 4, len + 4);
        EXPECT_EQ(be32(i + 8 + len), crc32(0, reinterpret_cast<const Bytef*>(body.data()), static_cast<uInt>(body.size()))) << type;
        if (type == "IHDR") w = be32(i + 8), h = be32(i + 12);
        if (type == "IDAT") idat += data;
        i += 12 + len;
    }
    ASSERT_EQ(w, 300u);
    ASSERT_EQ(h, 150u);
    const size_t stride = w * 4;
    std::vector<uint8_t> raw(h * (stride + 1));
    uLongf got = raw.size();
    ASSERT_EQ(uncompress(raw.data(), &got, reinterpret_cast<const Bytef*>(idat.data()), static_cast<uLong>(idat.size())), Z_OK);
    ASSERT_EQ(got, raw.size());
    std::vector<uint8_t> px(h * stride);
    bool filters[5] = {};
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t f = raw[y * (stride + 1)];
        ASSERT_LT(f, 5);
        filters[f] = true;
        for (size_t i = 0; i < stride; ++i) {
            const int a = i >= 4 ? px[y * stride + i - 4] : 0, b = y ? px[(y - 1) * stride + i] : 0, c = i >= 4 && y ? px[(y - 1) * stride + i - 4] : 0;
            int pr = f == 1 ? a : f == 2 ? b : f == 3 ? (a + b) / 2 : 0;
            if (f == 4) {
                const int q = a + b - c, pa = std::abs(q - a), pb = std::abs(q - b), pc = std::abs(q - c);
                pr = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
            }
            px[y * stride + i] = static_cast<uint8_t>(raw[y * (stride + 1) + 1 + i] + pr);
        }
    }
    uint32_t sum = 0;
    for (uint8_t v : px) sum = sum * 31 + v;
    EXPECT_EQ(sum, want);
    EXPECT_GE(filters[0] + filters[1] + filters[2] + filters[3] + filters[4], 2);
}

TEST(Script, WebGLDrawsAndChecks) {
    Page p(R"(<body><canvas id=c width=16 height=8></canvas><script>
        const c = document.getElementById('c'), gl = c.getContext('webgl', { antialias: false });
        if (!gl) console.log('none');
        else {
          const sh = (t, s) => { const x = gl.createShader(t); gl.shaderSource(x, s); gl.compileShader(x); return x; };
          const p = gl.createProgram();
          gl.attachShader(p, sh(gl.VERTEX_SHADER, 'attribute vec2 a; void main() { gl_Position = vec4(a, 0, 1); }'));
          gl.attachShader(p, sh(gl.FRAGMENT_SHADER, 'precision mediump float; uniform vec4 k; void main() { gl_FragColor = k; }'));
          gl.linkProgram(p); gl.useProgram(p);
          gl.clearColor(0, 0, 1, 1); gl.clear(gl.COLOR_BUFFER_BIT);
          gl.enableVertexAttribArray(0);
          gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 0, 64);
          const refused = gl.getError();   // no buffer bound, an offset: refused
          gl.drawArrays(gl.TRIANGLES, 0, 3);
          const unbacked = gl.getError();   // an attribute without a buffer: nothing drawn
          const b = gl.createBuffer(); gl.bindBuffer(gl.ARRAY_BUFFER, b);
          gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 0, -1, -1, 1, 0, -1, 0, 1, -1, 1]), gl.STATIC_DRAW);
          gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 0, 0);
          gl.uniform4fv(gl.getUniformLocation(p, 'k'), [1, 0, 0, 1]);
          gl.drawArrays(gl.TRIANGLES, 0, 6);   // the left half red
          const px = new Uint8Array(4), at = (x, y) => (gl.readPixels(x, y, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, px), px.join(','));
          gl.readPixels(0, 0, 16, 8, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(16));
          const short = gl.getError();
          const t = gl.createTexture(); gl.bindTexture(gl.TEXTURE_2D, t);
          gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([9, 8, 7, 6]));
          const fb = gl.createFramebuffer(); gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
          gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, t, 0);
          const fromTexture = at(0, 0);
          gl.bindFramebuffer(gl.FRAMEBUFFER, null);
          console.log(String(gl), refused, unbacked, at(2, 4), at(12, 4), short, fromTexture, gl.getError(), gl.drawingBufferWidth,
                      c.getContext('2d'), gl.getParameter(gl.FRAMEBUFFER_BINDING), gl.isBuffer(b));
        }
        </script>)");
    if (p.console == "log:none\n") GTEST_SKIP() << "no WebGL here (no EGL driver)";
    EXPECT_EQ(p.console, "log:[object WebGLRenderingContext] 1282 1282 255,0,0,255 0,0,255,255 1282 9,8,7,6 0 16 null null true\n") << p.console;
}

// A uniform's place by its whole name, as three.js asks for its lights' (they were all dark:
// an index over ten digits was looked for in all that follows the bracket).
TEST(Script, WebGLFindsUniformsInArraysOfStructs) {
    Page p(R"(<body><canvas id=c width=4 height=4></canvas><script>
        const gl = document.getElementById('c').getContext('webgl2');
        if (!gl) console.log('none');
        else {
          const sh = (t, s) => { const x = gl.createShader(t); gl.shaderSource(x, s); gl.compileShader(x); return x; };
          const p = gl.createProgram();
          gl.attachShader(p, sh(gl.VERTEX_SHADER, '#version 300 es\nin vec4 a; void main() { gl_Position = a; }'));
          gl.attachShader(p, sh(gl.FRAGMENT_SHADER, '#version 300 es\nprecision highp float; struct Light { vec3 direction; vec3 color; float k[2]; };' +
              'uniform Light directionalLights[2]; out vec4 o; void main() { o = vec4(directionalLights[0].direction * directionalLights[1].color * directionalLights[1].k[1], 1); }'));
          gl.linkProgram(p); gl.useProgram(p);
          const at = (n) => gl.getUniformLocation(p, n);
          gl.uniform3f(at('directionalLights[0].direction'), 1, 2, 3);
          console.log(gl.getUniform(p, at('directionalLights[0].direction')).join(), !!at('directionalLights[1].k[1]'),
                      at('directionalLights[1].k[00000000001]'), at('directionalLights[00000000000].color'), at('directionalLights[7].color'), gl.getError());
        }
        </script>)");
    if (p.console == "log:none\n") GTEST_SKIP() << "no WebGL here (no EGL driver)";
    EXPECT_EQ(p.console, "log:1,2,3 true null null null 0\n") << p.console;
}

TEST(Script, BlankFramesDocumentsAreShown) {
    Page p(R"(<body><iframe id=a></iframe><iframe id=b></iframe><iframe id=c src="https://x.example/"></iframe><script>
        const a = document.getElementById('a'), b = document.getElementById('b'), c = document.getElementById('c');
        a.contentDocument.body.innerHTML = '<i>one</i>';
        const d = b.contentWindow.document; d.open(); d.write('<p>two'); d.write('</p>'); d.close();
        c.contentDocument.body.textContent = 'not shown';
        console.log(d.body.innerHTML);
        </script>)");
    p.deliver();
    const auto frame = [&](const char* id) -> std::string {
        std::vector<const Node*> todo{p.doc->root()};
        while (!todo.empty()) {
            const Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) {
                const Node* d = p.script->frameDocument(n);
                return d ? serializeChildren(*d) : "none";
            }
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
        return "no frame";
    };
    EXPECT_EQ(frame("a"), "<!DOCTYPE html><html><head></head><body><i>one</i></body></html>");
    EXPECT_EQ(frame("b"), "<!DOCTYPE html><html><head></head><body><p>two</p></body></html>");
    EXPECT_EQ(frame("c"), "none");   // (something's loaded in it)
    EXPECT_EQ(p.console, "log:<p>two</p>\n");
}

// Going somewhere through a frame's location loads it in the frame, not the page
// (YouTube's live chat replaced its frame's, and the whole tab went to the chat).
TEST(Script, FramesLocationMovesOnlyTheFrame) {
    Page p(R"(<body><iframe id=a></iframe><iframe id=b></iframe><iframe id=c></iframe><script>
        const a = document.getElementById('a'), b = document.getElementById('b'), c = document.getElementById('c');
        const before = a.contentDocument.location.href;
        a.contentDocument.location.replace('/chat?v=1');
        b.contentWindow.location.href = 'other.html';
        c.contentWindow.location = 'third.html#x';
        const parsed = new DOMParser().parseFromString('<p>', 'text/html');
        console.log(before, a.getAttribute('src'), b.getAttribute('src'), c.getAttribute('src'),
                    parsed.location, document.location === location, a.contentWindow.location.pathname);
        </script>)");
    p.deliver();
    EXPECT_EQ(p.navigated, "");
    EXPECT_EQ(p.console, "log:about:blank https://example.org/chat?v=1 https://example.org/dir/other.html "
                         "https://example.org/dir/third.html#x null true /chat\n") << p.console;
}

// A custom element's definition found by its class: getName, one class under two names,
// and constructing it with new.
TEST(Script, CustomElementsByClass) {
    Page p(R"(<body><script>
        class A extends HTMLElement {}
        class B extends HTMLElement {}
        customElements.define('x-a', A);
        customElements.define('x-b', B);
        let again = 'none';
        try { customElements.define('x-c', A); } catch (e) { again = e.name; }
        const made = new B();
        console.log(customElements.getName(A), customElements.getName(B), customElements.getName(class C {}), again,
                    made.tagName, made instanceof B, customElements.get('x-b') === B, customElements.get('x-c'));
        </script>)");
    EXPECT_EQ(p.console, "log:x-a x-b null NotSupportedError X-B true true undefined\n") << p.console;
}

// The window's location lives through collections: only native accessors hold it, and
// it went at the first collection once document.location became one (its parts read
// from freed memory).
TEST(Script, LocationOutlivesCollections) {
    struct Stress {
        Stress() { setenv("XWEB_GC_STRESS", "2000", 1); }
        ~Stress() { unsetenv("XWEB_GC_STRESS"); }
    } stress;
    Page p(R"(<body><script>
        let junk = [];
        for (let i = 0; i < 30000; ++i) junk.push({ i, s: 'x' + i });
        junk = null;
        for (let i = 0; i < 30000; ++i) ({ i, s: 'y' + i });
        console.log(location.hostname, location.pathname, document.location.href, document.location === location);
        </script>)");
    EXPECT_EQ(p.console, "log:example.org /dir/page.html https://example.org/dir/page.html true\n") << p.console;
}

// The page's own document.location still goes somewhere.
TEST(Script, DocumentLocationMovesThePage) {
    Page p(R"(<body><script>document.location = 'next.html';</script>)");
    EXPECT_EQ(p.navigated, "https://example.org/dir/next.html");
}

TEST(Script, BlankFramesRunTheirScripts) {
    Page p(R"(<body><iframe id=a></iframe><iframe id=c src="https://x.example/"></iframe><script>
        var outer = 'page', shadow = 'global';
        const w = document.getElementById('a').contentWindow;
        w.handed = 5;
        const d = w.document;
        d.open();
        d.write('<script>var inner = handed + 1; function f() { return [outer, inner, window === parent ? "same" : "own", document === parent.document].join(":"); }' +
                ' function g() { return shadow; } let mine = 1; parent.fromFrame = typeof f + typeof mine;<\/script>');
        d.close();
        const s = d.createElement('script');
        s.textContent = 'var late = inner * 2';
        d.body.appendChild(s);
        // (Something loaded in it: its document isn't the frame's, and runs nothing.)
        const cd = document.getElementById('c').contentDocument, cs = cd.createElement('script');
        cs.textContent = 'parent.ranInC = true';
        cd.body.appendChild(cs);
        let before;
        for (let i = 0; i < 3000; i++) before = w.g();
        w.shadow = 'frame';
        console.log(w.inner, w.f(), w.late, typeof inner, fromFrame, typeof ranInC, 'outer' in w, w.hasOwnProperty('outer'), before, w.g());
        </script>)");
    EXPECT_EQ(p.console, "log:6 page:6:own:false 12 undefined functionnumber undefined true false global frame\n");
}

// A page may give an event fields of its own, and they stay as it goes on up (daum.net's
// framework does, for each it handles: its script stopped there).
TEST(Script, AnEventsFieldsCanBeRedefined) {
    Page p(R"(<body><div id=a><p id=b></p></div><script>
        const a = document.getElementById('a'), b = document.getElementById('b'), said = [];
        a.addEventListener('click', e => {
          said.push(e.currentTarget.id, e.target.id);
          Object.defineProperty(e, 'currentTarget', { configurable: true, get() { return b; } });
          Object.defineProperty(e, 'target', { configurable: true, value: a });
          said.push(e.currentTarget.id, e.target.id);
        });
        document.body.addEventListener('click', e => said.push(e.currentTarget.id, e.target.id, e.eventPhase));
        b.addEventListener('click', e => { said.push(e.currentTarget.id); e.preventDefault(); });
        let last;
        b.addEventListener('click', e => { last = e; });
        b.click();
        said.push(last.currentTarget.id, last.eventPhase, last.defaultPrevented);
        const plain = new MouseEvent('click', { bubbles: true, clientX: 5 });
        Object.defineProperty(plain, 'clientX', { value: 7 });
        b.dispatchEvent(plain);
        said.push(plain.clientX);
        console.log(said.join(' '));
    </script>)");
    // (Both clicks: at b, at a before and after its own fields, at the body with those still.)
    EXPECT_EQ(p.console, "log:b a b b a b a 3 b 0 true b a b b a b a 3 7\n");
}

// An event fired by the browser outlives the collections its handlers' microtasks start.
// (Read when freed, it's only sure to be seen with AddressSanitizer.)
TEST(Script, AnEventIsKeptThroughItsMicrotasks) {
    setenv("XWEB_GC_STRESS", "1", 1);
    {
        Page p(R"(<body><script>
            const s = document.createElement('script');
            s.src = 'chunk.js';
            s.onload = () => { Promise.resolve().then(() => { let n = 0; for (let i = 0; i < 300000; i++) n += [{ i }].length; console.log('made', n); }); };
            document.body.appendChild(s);
            </script>)");
        p.deliver();
        EXPECT_EQ(p.console, "log:chunk ran undefined\nlog:made 300000\n");
    }
    unsetenv("XWEB_GC_STRESS");
}

// A sandboxed frame's scripts don't run, unless it allows them and its origin both: not
// those written, put in, or fetched; whenever it was sandboxed.
TEST(Script, SandboxedBlankFramesRunNothing) {
    Page p(R"(<body><iframe sandbox></iframe><iframe sandbox="allow-same-origin"></iframe><iframe sandbox="allow-scripts"></iframe>
        <iframe sandbox="Allow-Scripts allow-forms ALLOW-SAME-ORIGIN"></iframe><iframe></iframe><iframe sandbox></iframe><script>
        const frames = [...document.querySelectorAll("iframe")], ran = window.ran = [];
        frames.forEach((f, i) => {
          window['i' + i] = i;
          const d = f.contentDocument;
          if (i === 4) f.setAttribute('sandbox', '');          // since it was made
          if (i === 5) f.removeAttribute('sandbox');           // (what it was made with stays)
          d.write('<script>parent.ran.push("written ' + i + '")<\/script><script src="chunk.js"><\/script>');
          d.close();
          const s = d.createElement('script');
          s.textContent = 'ran.push("put ' + i + '")';
          d.body.appendChild(s);
        });
        console.log(ran.join());
        </script>)");
    p.deliver();
    EXPECT_EQ(p.console, "log:written 3,put 3\nlog:chunk ran undefined\n") << p.console;
}

// What's in a blank frame is the frame's, live: clicks there are heard by its elements,
// its document and its window, where its handlers have its window as their global; those
// of a sandboxed one, and of a document of a script's own, don't run.
TEST(Script, BlankFramesAreLive) {
    Page p(R"X(<body><iframe id=a></iframe><iframe id=s sandbox="allow-same-origin"></iframe><p id=go></p><script>
        const out = window.out = [], w = a.contentWindow, d = a.contentDocument;
        d.write('<button id=b onclick="out.push(typeof mine, mine, window !== parent)">x</button><input id=i>');
        d.close();
        w.mine = 'own';
        const b = d.getElementById('b');
        b.addEventListener('click', (e) => out.push('element ' + e.clientY));
        d.addEventListener('click', () => out.push('document'));
        w.addEventListener('click', () => out.push('window'));
        addEventListener('click', () => out.push('NOT the page'));
        out.push(b.isConnected, d.defaultView === w, d.activeElement === d.body);
        // Nested: a blank frame in one.
        const n = d.createElement('iframe');
        d.body.appendChild(n);
        out.push(!!n.contentWindow, n.contentWindow.frameElement === n);
        n.remove();
        out.push(n.isConnected, n.contentWindow);
        const sd = s.contentDocument;
        sd.body.innerHTML = '<button id=sb onclick="parent.out.push(1), out.push(\'SANDBOXED RAN\')">x</button>';
        sd.addEventListener('click', () => out.push('the page hears it'));
        const own = new DOMParser().parseFromString('<p onclick="out.push(\'PARSED RAN\')">', 'text/html');
        own.querySelector('p').click();
        go.onchange = () => { out.push(document.activeElement === a, d.activeElement.id); d.body.append('more'); console.log(out.join(' ')); };
        </script>)X");
    const auto find = [&](const char* frame, const char* id) -> Node* {
        std::vector<Node*> todo{p.doc->root()};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id")) {
                if (*v == id) return n;
                if (*v == frame)
                    if (Node* d = p.script->frameDocument(n)) todo.push_back(d);
            }
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
        return nullptr;
    };
    Node *b = find("a", "b"), *sb = find("s", "sb"), *i = find("a", "i");
    ASSERT_TRUE(b && sb && i);
    EXPECT_TRUE(p.script->inFrame(b));
    EXPECT_FALSE(p.script->inFrame(p.doc->body()));
    (void)p.script->takeDirty();
    const uint64_t before = p.script->frameChanges();
    EXPECT_TRUE(p.script->click(b, 5, 7));
    EXPECT_TRUE(p.script->click(sb, 5, 7));
    EXPECT_EQ(p.script->frameChanges(), before);
    p.forms.focused = i;
    p.script->change(find("", "go"));
    EXPECT_EQ(p.script->frameChanges(), before + 1);
    EXPECT_FALSE(p.script->takeDirty());   // (the frame's to draw again, not the page)
    EXPECT_EQ(p.console, "log:true true true true true false  string own true element 7 document window the page hears it true i\n") << p.console;
}

// Scripts written into a blank frame together run in order, an external one waited for;
// its location is the page's, its document having been opened.
TEST(Script, BlankFramesScriptsRunInOrder) {
    Page p(R"(<body><iframe id=a></iframe><iframe id=b></iframe><script>
        const a = document.getElementById('a').contentWindow, b = document.getElementById('b').contentWindow;
        console.log(b.location.href, b.location.search.split('&').length);
        a.document.write('<script src="chunk.js"><\/script><script>console.log("inline after", window.chunkLoaded, window !== parent, ' +
                         'location.href === parent.location.href, location.search.length)<\/script>');
        a.document.close();
        console.log('page', typeof chunkLoaded, typeof a.chunkLoaded);
        </script>)");
    p.deliver();
    EXPECT_EQ(p.console, "log:about:blank 1\nlog:page undefined undefined\nlog:chunk ran undefined\nlog:inline after true true true 0\n") << p.console;
}

// Ports sent in messages, within a page: they arrive in e.ports (and in the data), with
// what was waiting for them; and a blank frame's window hears messages.
TEST(Script, PortsAreSentInMessages) {
    Page p(R"(<body><iframe id=a></iframe><script>
        const out = [], a = new MessageChannel(), b = new MessageChannel();
        a.port1.postMessage('early');   // waits in port2, and goes with it
        addEventListener('message', (e) => {
          out.push(e.data.n, e.ports.length, e.data.port === e.ports[0], e.ports[0] instanceof MessagePort);
          e.ports[0].onmessage = (m) => {
            out.push(m.data, m.ports.length);
            if (m.ports[0]) m.ports[0].postMessage('by the second');
          };
        });
        postMessage({ n: 1, port: a.port2 }, '*', [a.port2]);
        a.port1.postMessage('late', [b.port2]);
        b.port1.onmessage = (m) => { out.push(m.data); console.log(out.join(' ')); };
        for (const f of [() => postMessage(1, '*', [a.port2]), () => structuredClone(b.port1), () => a.port1.postMessage(1, [a.port1])])
          try { f(); out.push('no'); } catch (e) { out.push(e.name); }
        const w = document.getElementById('a').contentWindow;
        w.document.write('<script>addEventListener("message", (e) => console.log("frame", e.data, e.ports.length)); onmessage = (e) => console.log("on", e.data);<\/script>');
        w.document.close();
        w.postMessage('hello', '*', [new MessageChannel().port1]);
        </script>)");
    for (int i = 0; i < 20; ++i) p.script->tick();
    EXPECT_EQ(p.console, "log:frame hello 1\nlog:on hello\n"
                         "log:DataCloneError DataCloneError DataCloneError 1 1 true true early 0 late 1 by the second\n") << p.console;
}

// And between a page and its frame, each in an engine of its own: the ends in the two
// talk, one sent on again (back to the page) as well; an engine's numbers for another's
// ends do nothing.
TEST(Script, PortsCrossBetweenAPageAndItsFrame) {
    auto outer_doc = parseHtml(R"(<body><iframe id=f></iframe><script>
        document.getElementById('f').src = 'https://frame.example/w.html';
        const f = document.getElementById('f'), c = new MessageChannel(), log = [];
        c.port1.onmessage = (e) => {
          log.push('port1: ' + e.data + ' ' + e.ports.length);
          if (e.ports[0]) { e.ports[0].onmessage = (m) => { log.push('back: ' + m.data); console.log(log.join('; ')); }; c.port1.postMessage('got it'); }
        };
        c.port1.postMessage('early');
        f.contentWindow.postMessage({ take: c.port2 }, '*', [c.port2]);
        c.port1.postMessage('later');
        </script>)");
    auto inner_doc = parseHtml(R"(<body><script>
        addEventListener('message', (e) => {
          const p = e.ports[0], mine = new MessageChannel();
          // Ports claiming to be ends that aren't this frame's: closing one does nothing.
          const all = [], known = MessagePort.prototype._take;
          MessagePort.prototype._take = function (d, ports) { all.push(...ports); };
          for (let i = 1; i < 400; i++) { __xwebPortMessage(i, ['p', 0], [i % 2 ? i + 1 : i]); }
          MessagePort.prototype._take = known;
          console.log('forged ' + (all.length > 0));
          for (const x of all) { x.postMessage('forged'); x.close(); }
          console.log('frame: ' + (p === e.data.take) + ' ' + e.ports.length);
          p.onmessage = (m) => {
            if (m.data === 'got it') { mine.port1.postMessage('through'); return; }
            p.postMessage('re ' + m.data, m.data === 'later' ? [mine.port2] : []);
          };
        });
        </script>)");
    std::string console;
    std::unique_ptr<PageScript> outer, inner;
    std::vector<std::function<void()>> posted;
    PageScript::Host oh;
    oh.url = oh.base = "https://example.org/page.html";
    oh.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    oh.post_to_frame = [&](const Node*, std::shared_ptr<const CrossMessage> m, const std::string&) {
        posted.push_back([&, m] { inner->receiveMessage(m, "https://example.org", nullptr); });
    };
    PageScript::Host ih;
    ih.url = ih.base = "https://frame.example/w.html";
    ih.framed = true;
    ih.console = oh.console;
    outer = std::make_unique<PageScript>(*outer_doc, oh);
    outer->run([](const std::string&) { return std::nullopt; });
    inner = std::make_unique<PageScript>(*inner_doc, ih);
    inner->run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 100; ++i) {
        std::vector<std::function<void()>> now;
        now.swap(posted);
        for (auto& f : now) f();
        outer->tick();
        inner->tick();
    }
    EXPECT_EQ(console, "forged true\nframe: true 1\nport1: re early 0; port1: re later 1; back: through\n");
    // A message that's never delivered, its port with it; and one whose frame goes.
    posted.clear();
    inner.reset();
    for (int i = 0; i < 5; ++i) outer->tick();
}

TEST(Script, ImageBitmapsAndBlobOrigins) {
    Page p(R"(<body><canvas id=c width=4 height=4></canvas><script>
        const out = [new URL('blob:https://a.example/1-2').origin, new URL('blob:file:///x').origin, new URL('blob:nothing').origin];
        const d = new ImageData(2, 2); d.data.set([10, 20, 30, 255, 40, 50, 60, 255, 70, 80, 90, 255, 1, 2, 3, 255]);
        createImageBitmap(d).then(async b => {
          out.push(String(b), b.width, b.height);
          const x = document.getElementById('c').getContext('2d');
          x.drawImage(b, 0, 0); out.push(Array.from(x.getImageData(1, 0, 1, 1).data).join('-'));
          const f = await createImageBitmap(b, { imageOrientation: 'flipY' });
          x.drawImage(f, 0, 0); out.push(Array.from(x.getImageData(0, 0, 1, 1).data).join('-'));
          const c = await createImageBitmap(b, 1, 1, 1, 1); out.push(c.width + 'x' + c.height);
          b.close(); out.push(b.width);
          await createImageBitmap(b).catch(e => out.push(e.name));
          await createImageBitmap({}).catch(e => out.push(e.name));
          console.log(out.join(' '));
        });
        </script>)");
    EXPECT_EQ(p.console, "log:https://a.example null null [object ImageBitmap] 2 2 40-50-60-255 70-80-90-255 1x1 0 InvalidStateError TypeError\n") << p.console;
}

TEST(Script, WebGL2TransfersAreChecked) {
    Page p(R"(<body><canvas id=c width=8 height=8></canvas><script>
        const gl = document.getElementById('c').getContext('webgl2', { antialias: false });
        if (!gl) console.log('none');
        else {
          const out = [String(gl), gl instanceof WebGLRenderingContext];
          // A buffer read back.
          const b = gl.createBuffer(); gl.bindBuffer(gl.COPY_READ_BUFFER, b);
          gl.bufferData(gl.COPY_READ_BUFFER, new Uint8Array([1, 2, 3, 4, 5]), gl.STATIC_DRAW);
          const got = new Uint8Array(3); gl.getBufferSubData(gl.COPY_READ_BUFFER, 1, got); out.push(got.join('-'));
          // An immutable texture written and read through a framebuffer.
          const t = gl.createTexture(); gl.bindTexture(gl.TEXTURE_2D, t); gl.texStorage2D(gl.TEXTURE_2D, 1, gl.RGBA8, 2, 2);
          gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, 2, 2, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(16).fill(7));
          const fb = gl.createFramebuffer(); gl.bindFramebuffer(gl.FRAMEBUFFER, fb);
          gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, t, 0);
          const px = new Uint8Array(16); gl.readPixels(0, 0, 2, 2, gl.RGBA, gl.UNSIGNED_BYTE, px); out.push(px[15]);
          // Row length counts: two rows of 4 pixels, not 2.
          gl.pixelStorei(gl.PACK_ROW_LENGTH, 4); gl.readPixels(0, 0, 2, 2, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(16)); out.push(gl.getError());
          gl.readPixels(0, 0, 2, 2, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(24)); out.push(gl.getError());
          gl.pixelStorei(gl.PACK_ROW_LENGTH, 0);
          // A pixel pack buffer bound: arrays refused, offsets taken.
          const pb = gl.createBuffer(); gl.bindBuffer(gl.PIXEL_PACK_BUFFER, pb); gl.bufferData(gl.PIXEL_PACK_BUFFER, 64, gl.STREAM_READ);
          gl.readPixels(0, 0, 2, 2, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(16)); out.push(gl.getError());
          gl.readPixels(0, 0, 2, 2, gl.RGBA, gl.UNSIGNED_BYTE, 0); out.push(gl.getError());
          gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
          // A uniform block, an unsigned uniform.
          const sh = (k, s) => { const x = gl.createShader(k); gl.shaderSource(x, s); gl.compileShader(x); return x; };
          const p = gl.createProgram();
          gl.attachShader(p, sh(gl.VERTEX_SHADER, '#version 300 es\nuniform B { vec4 k; }; uniform uint n; void main() { gl_Position = k * float(n); }'));
          gl.attachShader(p, sh(gl.FRAGMENT_SHADER, '#version 300 es\nprecision mediump float; out vec4 o; void main() { o = vec4(1); }'));
          gl.linkProgram(p); gl.useProgram(p);
          const n = gl.getUniformLocation(p, 'n'); gl.uniform1ui(n, 3);
          out.push(gl.getProgramParameter(p, gl.LINK_STATUS), gl.getUniformBlockIndex(p, 'B'), gl.getActiveUniformBlockName(p, 0),
                   gl.getUniform(p, n), gl.getError(), gl.getParameter(gl.PIXEL_PACK_BUFFER_BINDING));
          console.log(out.join(' '));
        }
        </script>)");
    if (p.console == "log:none\n") GTEST_SKIP() << "no WebGL here (no EGL driver)";
    EXPECT_EQ(p.console, "log:[object WebGL2RenderingContext] false 2-3-4 7 1282 0 1282 0 true 0 B 3 0 \n") << p.console;
}

TEST(Script, CanvasTextIsPlacedByAlignAndBaseline) {
    Page p(R"(<body><canvas id=c width=40 height=30></canvas><script>
        const x = document.getElementById('c').getContext('2d');
        x.fillStyle = '#00ff00';
        x.textAlign = 'right'; x.textBaseline = 'top';
        x.fillText('ab', 30, 5);   // 10 wide, 10 tall: x 20..30, y 5..15
        const a = (X, Y) => x.getImageData(X, Y, 1, 1).data[3];
        console.log(x.measureText('abcd').width, a(25, 10), a(15, 10), a(25, 3), a(25, 17));
        </script>)");
    EXPECT_EQ(p.console, "log:20 255 0 0 0\n") << p.console;
}

TEST(Script, IntlFormattersCanBeCalledWithoutNew) {
    Page p(R"(<body><script>
        const d = Intl.DateTimeFormat(), n = Intl.NumberFormat('en-US');
        let threw = false;
        try { Intl.PluralRules(); } catch (e) { threw = e instanceof TypeError; }
        console.log(typeof d.resolvedOptions().timeZone, n.format(1234.5), d instanceof Intl.DateTimeFormat, typeof Intl.Collator().compare, threw);
        </script>)");
    EXPECT_EQ(p.console, "log:string 1,234.5 true function true\n") << p.console;
}

TEST(Script, OffsetParentEndsAtTheBody) {
    // Bing walks `do { ... } while (n = n.offsetParent)`: it has to end.
    Page p(R"(<body><div id=d><span id=s>x</span></div><script>
        let n = document.getElementById('s'), hops = 0;
        do { hops++; } while ((n = n.offsetParent) && hops < 100);
        console.log(hops, document.body.offsetParent, document.documentElement.offsetParent, document.createElement('i').offsetParent,
                    document.getElementById('s').offsetParent === document.body);
        </script>)");
    EXPECT_EQ(p.console, "log:2 null null null true\n") << p.console;
}

TEST(Script, ScriptsLinksAndTitlesHaveText) {
    Page p(R"(<head><title>T</title><script type="text/rms">var fromRms = 7;</script></head><body><a href=#>link</a><script>
        const rms = [...document.scripts].find(s => s.type === 'text/rms');
        (0, eval)(rms.text);
        console.log(fromRms, document.querySelector('a').text, document.querySelector('title').text);
        </script>)");
    EXPECT_EQ(p.console, "log:7 link T\n") << p.console;
}

TEST(Script, ChildNodesAndChildrenAreLive) {
    Page p(R"(<body><div id=d><i></i><b class=x></b>text</div><script>
        const d = document.getElementById('d');
        const nodes = d.childNodes, kids = d.children, xs = document.getElementsByClassName('x'), bs = d.getElementsByTagName('b');
        const before = [nodes.length, kids.length, xs.length, bs.length];
        const f = document.createDocumentFragment();
        let moved = 0;
        for (; nodes.length && moved < 100; moved++) f.appendChild(nodes[0]);   // Bing's sj_appHTML
        const b = document.createElement('b'); b.className = 'x'; d.appendChild(b);
        console.log(before.join(), moved, nodes.length, kids.length, xs.length, bs.length, d.childNodes === nodes,
                    nodes instanceof NodeList, Array.isArray(nodes), [...nodes].length, Array.from(kids)[0] === b, nodes.item(0) === b);
        </script>)");
    EXPECT_EQ(p.console, "log:3,2,1,1 3 1 1 1 1 true true false 1 true true\n") << p.console;
}

TEST(Script, LiveListsSurviveCollection) {
    Page p(R"(<head><title>t</title></head><body><script>
        const l = document.getElementsByTagName('head');
        const first = l[0];
        let junk = [];
        for (let i = 0; i < 200000; i++) { junk.push({ i, s: 'x' + i }); if (junk.length > 1000) junk = []; }
        const again = document.getElementsByTagName('head');
        console.log(l.length, l[0] === first, again[0] === first, Array.from(again).length, !!again[0]);
        </script>)");
    EXPECT_EQ(p.console, "log:1 true true 1 true\n") << p.console;
}

TEST(Script, PerformanceEntriesHaveTheirInterfaces) {
    Page p(R"(<body><script>
        performance.mark('m');
        const [nav] = performance.getEntriesByType('navigation');
        console.log(nav instanceof PerformanceNavigationTiming, nav instanceof PerformanceEntry,
                    performance.getEntriesByName('m')[0] instanceof PerformanceMark);
        </script>)");
    EXPECT_EQ(p.console, "log:true true true\n") << p.console;
}

TEST(Script, ACustomElementsOwnPropertiesStayItsOwn) {
    // Reddit's <zoomable-img> keeps its <img> in this.media: not the <link media> attribute.
    Page p(R"(<body><zoomable-img><img src="a.png" alt=""></zoomable-img><link id=l media=print><script>
        class Z extends HTMLElement {
          connectedCallback() { this.media = this.querySelector('img'); this.sizes = 3; }
        }
        customElements.define('zoomable-img', Z);
        const z = document.querySelector('zoomable-img');
        console.log(typeof z.media.addEventListener, z.sizes, z.hasAttribute('media'), document.getElementById('l').media);
        </script>)");
    EXPECT_EQ(p.console, "log:function 3 false print\n") << p.console;
}

TEST(Script, ElementsSayTheirNamespace) {
    // Vue's hydration asks namespaceURI.includes("svg") of every element (namu.wiki).
    Page p(R"(<body><svg><circle/></svg><script>
        console.log(document.body.namespaceURI, document.querySelector('circle').namespaceURI.includes('svg'),
                    document.createElement('div').prefix);
        </script>)");
    EXPECT_EQ(p.console, "log:http://www.w3.org/1999/xhtml true null\n") << p.console;
}

TEST(Script, QuerySelectorKnowsHas) {
    // CNN's menu script asks for ':has(...)' with an attribute selector inside.
    Page p(R"(<body><ul><li class=s><a class=l data-t="Live TV">x</a></li><li class=s><a class=l>y</a></li></ul><script>
        console.log(document.querySelectorAll('.s:has(.l[data-t="Live TV"])').length, document.querySelectorAll('li:has(+ li)').length,
                    document.querySelector('ul:has(> li > a)') !== null, document.querySelectorAll('li:not(:has(a[data-t]))').length);
        </script>)");
    EXPECT_EQ(p.console, "log:1 1 true 1\n") << p.console;
}

TEST(Script, AScriptsPromisesStillSeeItAsCurrent) {
    // The microtask checkpoint comes before currentScript is restored (Turbopack's
    // runtime awaits, then asks for document.currentScript.src).
    Page p(R"(<body><script id=s>
        Promise.resolve().then(() => console.log(document.currentScript && document.currentScript.id));
        setTimeout(() => console.log(document.currentScript));
        </script>)");
    p.script->tick();
    EXPECT_EQ(p.console, "log:s\nlog:null\n") << p.console;
}

TEST(Script, ReadableStreamsRead) {
    // X's server-rendered data comes as new ReadableStream({ start(controller) { ... } }).
    Page p(R"(<body><script>
        const out = [];
        const s = new ReadableStream({ start(c) { c.enqueue(1); c.enqueue(2); c.close(); } });
        (async () => {
          for await (const v of s) out.push(v);
          let n = 0;
          const pulled = new ReadableStream({ pull(c) { if (++n > 3) c.close(); else c.enqueue(n * 10); } });
          const [a, b] = pulled.tee();
          const ra = a.getReader();
          let r;
          while (!(r = await ra.read()).done) out.push(r.value);
          const t = new TransformStream({ transform(ch, c) { c.enqueue(ch + 1); } });
          const piped = b.pipeThrough(t).getReader();
          while (!(r = await piped.read()).done) out.push(r.value);
          const e = new ReadableStream({ start(c) { c.error(new Error('x')); } });
          try { await e.getReader().read(); } catch (err) { out.push(err.message); }
          console.log(out.join(), s.locked, typeof performance.setResourceTimingBufferSize);
        })();
        </script>)");
    for (int i = 0; i < 5; ++i) p.script->tick();
    EXPECT_EQ(p.console, "log:1,2,10,20,30,11,21,31,x false function\n") << p.console;
}

static Node* byId(Page& p, const std::string& id) {
    const std::function<Node*(Node*)> in = [&](Node* n) -> Node* {
        if (const std::string* a = n->attr("id"); a && *a == id) return n;
        for (Node* c : n->children)
            if (Node* found = in(c)) return found;
        return nullptr;
    };
    return in(p.doc->root());
}

// One element's style asked for after a change: by the rules found before, when no style
// sheet has changed since. Each way one can change is told of (sameSheets), and either way
// the answer is what styling the whole page afresh gives.
TEST(Script, StyleSheetsKeptUntilOneChanges) {
    struct Step {
        const char* name;
        const char* script;
        bool same;   // no sheet changed
    };
    const std::vector<Step> steps = {
        {"a class", "t.className = 'a'", true},
        {"elements put in", "for (let i = 0; i < 3; ++i) box.appendChild(document.createElement('p'))", true},
        {"text", "t.textContent = 'other'", true},
        {"a style attribute and a class", "t.style.width = '9px'; box.className = 'b'", true},
        {"an element taken out", "box.lastChild.remove()", true},
        {"in a shadow tree, a class", "inner.className = 'a'", true},
        {"a <style> put in", "s2 = document.createElement('style'); s2.textContent = '#t { color: rgb(1, 0, 0) }'; document.head.appendChild(s2)", false},
        {"a class after it", "t.className = 'c'", true},
        {"its text changed", "s2.textContent = '#t { color: rgb(2, 0, 0) }'", false},
        {"its text node's data", "s2.firstChild.data = '#t { color: rgb(3, 0, 0) }'", false},
        {"its media", "s2.media = 'print'", false},
        {"its media again", "s2.removeAttribute('media')", false},
        {"moved before the first", "document.head.insertBefore(s2, document.head.firstChild)", false},
        {"insertRule", "s2.sheet.insertRule('#t { color: rgb(4, 0, 0) !important }', 0)", false},
        {"deleteRule", "s2.sheet.deleteRule(0)", false},
        {"taken out", "s2.remove()", false},
        {"innerHTML with one in it", "box2.innerHTML = '<div><style>#t { color: rgb(5, 0, 0) !important }</style></div>'", false},
        {"innerHTML without", "box2.innerHTML = '<i>x</i>'", false},
        {"adopted", "cs = new CSSStyleSheet(); cs.replaceSync('#t { color: rgb(6, 0, 0) !important }'); document.adoptedStyleSheets = [cs]", false},
        {"the adopted one changed", "cs.replaceSync('#t { color: rgb(7, 0, 0) !important }')", false},
        {"a shadow tree's <style> changed", "root.querySelector('style').textContent = '.a { color: rgb(8, 0, 0) }'", false},
        {"a shadow tree's adopted", "cs2 = new CSSStyleSheet(); cs2.replaceSync('.a { color: rgb(9, 0, 0) !important }'); root.adoptedStyleSheets = [cs2]", false},
        {"another shadow tree", "h2 = document.createElement('div'); box2.appendChild(h2); h2.attachShadow({ mode: 'open' }).innerHTML = '<style>:host { color: red }</style>'", false},
        {"and that taken out", "h2.remove()", false},
        {"a class at the end", "inner.className = 'a b'; t.className = 'a'", true},
    };
    std::string list;
    for (const Step& st : steps) list += std::string("() => { ") + st.script + " },\n";
    Page p(R"(<!doctype html><head><style>.a { font-size: 21px } .b { font-size: 22px } .c { font-size: 23px } p { width: 5px }</style></head>
        <body><div id=box><p id=t>t</p></div><div id=box2></div><div id=host></div><script>
        const t = document.getElementById('t'), box = document.getElementById('box'), box2 = document.getElementById('box2');
        const root = document.getElementById('host').attachShadow({ mode: 'open' });
        root.innerHTML = '<style>.a { color: rgb(0, 9, 0) } .b { font-size: 31px }</style><span id=inner>x</span>';
        const inner = root.getElementById('inner'); let s2, cs, cs2, h2;
        const steps = [)" + list + R"(];
        const next = () => { steps.shift()(); console.log('step'); if (steps.length) requestAnimationFrame(next); };
        requestAnimationFrame(next);
        </script>)");
    const css::MediaContext media{800, 600};
    std::vector<const Node*> a, b;
    const auto settle = [&] {
        bool sheets = false;
        (void)p.script->takeDirty();
        (void)p.script->takeChanges(a, b, &sheets);
    };
    const Node* t = byId(p, "t");
    const Node* inner = nullptr;
    for (const Node* n : byId(p, "host")->shadow_root->children)
        if (n->attr("id")) inner = n;
    ASSERT_TRUE(t && inner);
    auto styles = std::make_unique<StyledDocument>(*p.doc, media);
    settle();
    size_t k = 0;
    for (int i = 0; i < 400 && k < steps.size(); ++i) {
        p.script->tick();
        if (static_cast<size_t>(std::count(p.console.begin(), p.console.end(), '\n')) == k) continue;   // (not its next step yet)
        const Step& st = steps[k++];
        EXPECT_TRUE(p.script->dirty()) << st.name;
        EXPECT_EQ(p.script->sameSheets(), st.same) << st.name;
        auto fresh = std::make_unique<StyledDocument>(*p.doc, media);
        for (const Node* n : {t, inner}) {
            const auto chain = StyledDocument::chainOf(n, *p.doc, media, {}, {}, nullptr, styles.get(), false, nullptr, p.script->sameSheets());
            ASSERT_TRUE(chain && chain->styleOf(n) && fresh->styleOf(n)) << st.name;
            EXPECT_EQ(chain->styleOf(n)->color, fresh->styleOf(n)->color) << st.name << (n == t ? "" : ", in the shadow tree");
            EXPECT_EQ(chain->styleOf(n)->font_size, fresh->styleOf(n)->font_size) << st.name << (n == t ? "" : ", in the shadow tree");
            EXPECT_EQ(chain->styleOf(n)->width.px, fresh->styleOf(n)->width.px) << st.name;
        }
        styles = std::move(fresh);
        settle();
    }
    EXPECT_EQ(k, steps.size()) << p.console;
}

TEST(Script, DragsAndWheelsAreToldAsTheyAre) {
    Page p(R"(<body><div id=map style="width:100px;height:100px"><b id=pin>x</b></div><p id=other>y</p><script>
        const map = document.getElementById('map'), other = document.getElementById('other');
        const say = e => console.log(e.type, e.target.id || e.target.nodeName, e.button, e.buttons, e.movementX, e.movementY, (e.shiftKey ? 'S' : '') + (e.ctrlKey ? 'C' : ''));
        for (const t of ['pointerdown', 'pointermove', 'pointerup', 'gotpointercapture', 'lostpointercapture', 'pointerleave']) map.addEventListener(t, say);
        other.addEventListener('pointerenter', say);
        document.documentElement.addEventListener('pointermove', e => { if (e.target === document.documentElement) say(e); });
        let take = true;
        map.addEventListener('pointerdown', e => { if (take) map.setPointerCapture(e.pointerId); });
        const steps = [
            () => { take = false; },
            () => { take = true; },
            () => { map.remove(); console.log(map.hasPointerCapture(1)); },
            () => { try { map.setPointerCapture(1); } catch (e) { console.log(e.name); } try { other.setPointerCapture(7); } catch (e) { console.log(e.name); }other.setPointerCapture(1); console.log(other.hasPointerCapture(1)); },
            () => { other.onwheel = e => { console.log(e.deltaX, e.deltaY, e.deltaMode, e.wheelDelta, e.ctrlKey, e instanceof WheelEvent); } },
            () => { other.onwheel = null; addEventListener('wheel', e => e.preventDefault()); },
            () => { document.addEventListener('wheel', e => e.preventDefault(), { passive: false }); },
        ];
        other.addEventListener('input', () => steps.shift()());
        </script>)");
    Node* map = byId(p, "map"); Node* pin = byId(p, "pin"); Node* other = byId(p, "other");
    const auto next = [&] { p.script->input(other); };
    auto said = [&] { return std::exchange(p.console, ""); };
    p.script->pointerMoved(pin, nullptr, 10, 10);
    EXPECT_EQ(said(), "log:pointermove pin -1 0 0 0 \n");
    p.script->setModifiers(1);
    p.script->pointerPressed(pin, true, 10, 10);
    EXPECT_TRUE(p.script->pointerHeld());
    // Over something else, and out of the window: the map's all the same, and nothing's entered.
    p.script->pointerMoved(other, pin, 15, 130);
    p.script->pointerMoved(nullptr, other, -40, 130);
    EXPECT_EQ(said(), "log:pointerdown pin 0 1 0 0 S\nlog:gotpointercapture map 0 1 0 0 S\nlog:pointermove map -1 1 5 120 S\nlog:pointermove map -1 1 -55 0 S\n");
    p.script->pointerPressed(nullptr, false, -40, 130);
    EXPECT_EQ(said(), "log:pointerup map 0 0 0 0 S\nlog:lostpointercapture map 0 0 0 0 S\n");
    // Let go: what it was over when that began is left now.
    p.script->setModifiers(0);
    p.script->pointerMoved(other, nullptr, 20, 130);
    EXPECT_EQ(said(), "log:pointerleave map -1 0 0 0 \nlog:pointerenter other -1 0 0 0 \n");
    // Not taken: the page's root hears of a drag that leaves the window.
    next();
    p.script->pointerPressed(other, true, 20, 130, 2);
    p.script->pointerMoved(nullptr, other, 20, 700);
    EXPECT_EQ(said(), "log:pointermove HTML -1 2 0 570 \n");
    p.script->pointerPressed(nullptr, false, 20, 700, 2);
    EXPECT_FALSE(p.script->pointerHeld());
    // Taken out of the page with the pointer: nobody has it.
    next();
    p.script->pointerPressed(map, true, 20, 20);
    next();
    said();
    p.script->pointerMoved(other, map, 25, 130);
    p.script->pointerPressed(other, false, 25, 130);
    next();   // (no button held: nothing to take)
    EXPECT_TRUE(p.console.ends_with("log:InvalidStateError\nlog:NotFoundError\nlog:false\n")) << p.console;
    said();

    // The wheel: kept by a listener that cancels it; not by one on the window, unless it says so.
    next();
    p.script->setModifiers(2);
    EXPECT_TRUE(p.script->wheel(other, 5, 6, 0, 100));
    EXPECT_EQ(said(), "log:0 100 0 -120 true true\n");
    next();
    EXPECT_TRUE(p.script->wheel(other, 5, 6, 0, 100));
    next();
    EXPECT_FALSE(p.script->wheel(other, 5, 6, 0, 100));
}

TEST(Script, KeysAreNamedByWhereTheyAre) {
    Page p(R"(<body><script>
        for (const t of ['keydown', 'keyup']) addEventListener(t, e => console.log(t, e.key, e.code, e.keyCode, e.location, e.repeat));
        </script>)");
    p.script->key(nullptr, true, "w", 'W', 0, 17);
    p.script->key(nullptr, true, "w", 'W', 0, 17);
    p.script->key(nullptr, false, "Unidentified", 0, 0, 17);
    p.script->key(nullptr, true, "\xE3\x85\x88", 0, 0, 17);   // ㅈ, the same key
    p.script->key(nullptr, false, "", 0, 0, 17);
    p.script->key(nullptr, true, " ", ' ', 0, 57);
    p.script->key(nullptr, true, "Unidentified", 0, 1, 54);
    p.script->key(nullptr, true, "!", '!', 1, 2);
    p.script->key(nullptr, true, "ArrowLeft", 37, 0, 105);
    p.script->key(nullptr, true, "x", 'X', 0);
    EXPECT_EQ(p.console, "log:keydown w KeyW 87 0 false\nlog:keydown w KeyW 87 0 true\nlog:keyup w KeyW 87 0 false\nlog:keydown \xE3\x85\x88 KeyW 87 0 false\n"
                         "log:keyup \xE3\x85\x88 KeyW 87 0 false\nlog:keydown   Space 32 0 false\nlog:keydown Shift ShiftRight 16 2 false\n"
                         "log:keydown ! Digit1 49 0 false\nlog:keydown ArrowLeft ArrowLeft 37 0 false\nlog:keydown x KeyX 88 0 false\n") << p.console;
}

TEST(Script, EventsGoThroughShadowTrees) {
    Page p(R"(<body><x-b id="host"><i id="light">text</i></x-b><script>
        const root = host.attachShadow({mode: 'open'});
        root.innerHTML = '<button id="inner"><slot></slot></button>';
        const inner = root.getElementById('inner');
        const name = n => n === window ? 'window' : n === document ? 'document' : n === root ? 'root' : n.id || n.localName;
        const log = (at) => e => console.log(at, name(e.target), e.composedPath().map(name).join());
        inner.addEventListener('click', log('inner'));
        host.addEventListener('click', log('host'));
        document.addEventListener('click', log('document'));
        host.addEventListener('focus', log('host focus'));
        host.addEventListener('made', log('host made'));
        inner.addEventListener('made', log('inner made'));
        let kept; document.addEventListener('click', e => kept = e, {once: true});
        inner.click();
        console.log('after', name(kept.target), kept.composedPath().length);
        light.click();
        inner.dispatchEvent(new Event('made', {bubbles: true}));
        inner.dispatchEvent(new Event('made', {bubbles: false, composed: true}));
        inner.dispatchEvent(new FocusEvent('focus', {composed: true}));
        const shut = document.createElement('div'); shut.id = 'shut'; document.body.append(shut);
        const closed = shut.attachShadow({mode: 'closed'}); closed.innerHTML = '<b id="b"></b>';
        shut.addEventListener('click', log('shut'));
        closed.firstChild.addEventListener('click', e => console.log('b', e.composedPath().length));
        closed.firstChild.click();
        </script>)");
    EXPECT_EQ(p.console, "log:inner inner inner,root,host,body,html,document,window\nlog:host host inner,root,host,body,html,document,window\n"
                         "log:document host inner,root,host,body,html,document,window\nlog:after host 0\n"
                         "log:inner light light,slot,inner,root,host,body,html,document,window\nlog:host light light,slot,inner,root,host,body,html,document,window\n"
                         "log:document light light,slot,inner,root,host,body,html,document,window\n"
                         "log:inner made inner inner,root\n"
                         "log:inner made inner inner,root,host,body,html,document,window\nlog:host made host inner,root,host,body,html,document,window\n"
                         "log:host focus host inner,root,host,body,html,document,window\n"
                         "log:b 7\nlog:shut shut shut,body,html,document,window\nlog:document shut shut,body,html,document,window\n") << p.console;
}

TEST(Script, OlderNamesHearWhatNobodyElseDoes) {
    Page p(R"(<body><p id=a>x</p><script>
        const a = document.getElementById('a'), say = e => console.log(e.type, e.currentTarget.nodeName, e.wheelDelta);
        a.addEventListener('mousewheel', say);
        document.body.addEventListener('wheel', say);
        document.body.addEventListener('mousewheel', say);
        a.dispatchEvent(new WheelEvent('wheel'));   // (a page's own has the name it has)
        console.log('onwheel' in a, 'onwheel' in document, a.onwheel, 'ontouchstart' in a);
        </script>)");
    EXPECT_EQ(std::exchange(p.console, ""), "log:true true null false\n");
    p.script->wheel(byId(p, "a"), 5, 5, 0, 100);
    EXPECT_EQ(p.console, "log:mousewheel P -120\nlog:wheel BODY -120\n") << p.console;
}

// An input method at work in a field: it's told as it goes, and the page's input knows it's not finished.
TEST(Script, ASyllableBeingPutTogether) {
    Page p(R"HTML(<body><input id=i><script>
        const i = document.getElementById('i');
        for (const t of ['compositionstart', 'compositionupdate', 'compositionend'])
            i.addEventListener(t, (e) => console.log(t, e instanceof CompositionEvent, e.data, e.bubbles));
        i.addEventListener('input', (e) => console.log(e.inputType, e.data, e.isComposing));
        </script></body>)HTML");
    p.console.clear();
    auto* i = p.byId("i");
    p.script->composition(i, "compositionstart", "");
    p.script->composition(i, "compositionupdate", "ha");
    p.script->typed(i, "", "insertCompositionText", "ha");
    p.script->composition(i, "compositionend", "ha");
    p.script->typed(i, "ha", "insertText", "x");
    EXPECT_EQ(p.console, "log:compositionstart true  true\nlog:compositionupdate true ha true\nlog:insertCompositionText ha true\n"
                         "log:compositionend true ha true\nlog:insertText x false\n") << p.console;
}

// A page asks before it's left: by cancelling, by returnValue, or by what its handler returns;
// not before the user has done anything in it.
TEST(Script, APageAsksBeforeItsLeft) {
    const auto asks = [](const std::string& script, bool acted = true) {
        Page p("<body><input id=i><script>" + script + "</script></body>");
        if (acted) (void)p.script->click(p.byId("i"), 1, 1);
        const bool may = p.script->mayAskBeforeLeaving(), does = p.script->asksBeforeLeaving();
        EXPECT_TRUE(may || !does) << script;   // (one that asks was known to be able to)
        return does;
    };
    {
        Page p("<body><input id=i><script>onbeforeunload = () => 1; onbeforeunload = null</script></body>");
        (void)p.script->click(p.byId("i"), 1, 1);
        EXPECT_FALSE(p.script->mayAskBeforeLeaving());
    }
    EXPECT_FALSE(asks(""));
    EXPECT_FALSE(asks("addEventListener('beforeunload', () => {})"));
    EXPECT_TRUE(asks("addEventListener('beforeunload', (e) => e.preventDefault())"));
    EXPECT_FALSE(asks("addEventListener('beforeunload', (e) => e.preventDefault())", false));
    EXPECT_TRUE(asks("addEventListener('beforeunload', (e) => { e.returnValue = 'Not saved' })"));
    EXPECT_FALSE(asks("addEventListener('beforeunload', (e) => { e.returnValue = '' })"));
    EXPECT_FALSE(asks("addEventListener('beforeunload', () => 'only a handler property may answer so')"));
    EXPECT_TRUE(asks("window.onbeforeunload = () => 'Not saved'"));
    EXPECT_FALSE(asks("window.onbeforeunload = () => undefined"));
    EXPECT_FALSE(asks("window.onbeforeunload = () => null"));
    EXPECT_TRUE(asks("document.body.setAttribute('onbeforeunload', 'return 1')"));
    EXPECT_FALSE(asks("onbeforeunload = () => 1; onbeforeunload = null"));
    EXPECT_TRUE(asks("addEventListener('beforeunload', (e) => { if (e instanceof BeforeUnloadEvent && e.cancelable && e.returnValue === '') e.preventDefault() })"));
    EXPECT_FALSE(asks("addEventListener('beforeunload', () => { throw 1 })"));
    // A key counts as a click does, but not a modifier alone, a shortcut or Escape.
    const auto by_key = [](const std::string& key, uint32_t modifiers) {
        Page p("<body><script>onbeforeunload = () => 1</script></body>");
        (void)p.script->key(nullptr, true, key, 0, modifiers);
        return p.script->asksBeforeLeaving();
    };
    EXPECT_TRUE(by_key("a", 0));
    EXPECT_TRUE(by_key("A", 1));
    EXPECT_FALSE(by_key("Alt", 4));
    EXPECT_FALSE(by_key("Shift", 0));
    EXPECT_FALSE(by_key("d", 4));
    EXPECT_FALSE(by_key("Escape", 0));
}

TEST(Script, GoingElsewhereOnThePageIsHashchange) {
    Page p(R"(<body><script>
        const at = location.href;
        addEventListener('hashchange', e => console.log(e instanceof HashChangeEvent, e.oldURL === at + '#one', location.hash, e.newURL === location.href));
        location.hash = 'one';
        console.log(location.hash, history.length);
        location.hash = '#one';
        location.replace('#two');
        console.log(location.href === at + '#two', history.length);
        </script>)");
    p.script->tick(false);
    p.script->fragmentChanged("http://example.com/#three");
    p.script->tick(false);
    EXPECT_EQ(p.navigated, "");
    EXPECT_EQ(p.console, "log:#one 2\nlog:true 2\nlog:true false #two false\nlog:true true #two true\nlog:true false #three true\n");
}

TEST(Script, BackAndForwardWithinThePage) {
    Page p(R"(<body><p id=go>x</p><script>
        const at = location.href, say = (...x) => console.log(...x);
        addEventListener('popstate', e => say('pop', e instanceof PopStateEvent, JSON.stringify(e.state), JSON.stringify(history.state), location.href.slice(at.length), history.length));
        addEventListener('hashchange', e => say('hash', e.oldURL.slice(at.length), e.newURL.slice(at.length)));
        history.replaceState({ n: 0 }, '');
        history.pushState({ n: 1 }, '', '?one');
        history.pushState({ n: 2 }, '');
        location.hash = 'three';
        say(history.length, location.href.slice(at.length), history.state);
        const steps = [
            () => { history.scrollRestoration = 'manual'; history.forward(); },
            () => { history.go(9); history.go(-9); },
            () => { history.pushState({ n: 'new' }, '', '?new'); console.log(history.length); },
        ];
        go.onclick = () => steps.shift()();
        </script>)");
    p.script->tick(false);
    EXPECT_EQ(std::exchange(p.console, ""), "log:4 ?one#three null\nlog:pop true null null ?one#three 4\nlog:hash ?one ?one#three\n");
    EXPECT_TRUE(p.script->traversed(2));
    EXPECT_EQ(std::exchange(p.console, ""), "log:pop true {\"n\":2} {\"n\":2} ?one 4\nlog:hash ?one#three ?one\n");
    EXPECT_TRUE(p.script->traversed(0));
    EXPECT_EQ(std::exchange(p.console, ""), "log:pop true {\"n\":0} {\"n\":0}  4\n");
    // Its own back() and forward(), with no browser to ask; nothing past the ends.
    p.script->click(byId(p, "go"), 5, 5);
    p.script->tick(false);
    EXPECT_EQ(std::exchange(p.console, ""), "log:pop true {\"n\":1} {\"n\":1} ?one 4\n");
    p.script->click(byId(p, "go"), 5, 5);
    p.script->tick(false);
    EXPECT_EQ(p.console, "");
    // Somewhere new from the middle: what was after it is gone.
    p.script->click(byId(p, "go"), 5, 5);
    EXPECT_EQ(std::exchange(p.console, ""), "log:3\n");
    EXPECT_FALSE(p.script->traversed(1));
    EXPECT_FALSE(p.script->traversed(2));
    EXPECT_EQ(p.console, "log:pop true {\"n\":1} {\"n\":1} ?one 3\nlog:pop true {\"n\":\"new\"} {\"n\":\"new\"} ?new 3\n");
}

TEST(Script, WhatMapsAndGamesAskFor) {
    Page p(R"(<head><style>a{color:red}@media print{b{}}</style></head><body><script>
        const s = new TextDecoder('x-user-defined').decode(new Uint8Array([0, 65, 127, 128, 255]));
        console.log([...s].map(c => c.charCodeAt(0) & 255).join(), s.charCodeAt(4).toString(16));
        console.log(navigator.getGamepads().length, navigator.getGamepads()[0]);
        const [style, media] = document.styleSheets[0].cssRules;
        console.log(style instanceof CSSStyleRule, style instanceof CSSRule, media instanceof CSSStyleRule, media instanceof CSSMediaRule, {} instanceof CSSRule);
        const table = [];
        table[3] = 'near'; table[2 ** 30 + 5] = 'far'; table[70000000] = 'mid';
        console.log(table[2 ** 30 + 5], table[70000000], table[3], table[2 ** 30], Object.keys(table).length);
        table[2 ** 30 + 5] += '!'; delete table[70000000];
        console.log(table[2 ** 30 + 5], 70000000 in table);
        </script>)");
    EXPECT_EQ(p.console, "log:0,65,127,128,255 f7ff\nlog:4 null\nlog:true true false true false\nlog:far mid near undefined 3\nlog:far! false\n") << p.console;
}

TEST(Script, ListenersEndWithTheirSignal) {
    Page p(R"(<body><script>
        const c = new AbortController(); let n = 0;
        addEventListener('x', () => ++n, { signal: c.signal });
        dispatchEvent(new Event('x')); c.abort(); dispatchEvent(new Event('x'));
        addEventListener('x', () => ++n, { signal: c.signal }); dispatchEvent(new Event('x'));
        console.log(n);
        </script>)");
    EXPECT_EQ(p.console, "log:1\n");
}

TEST(Script, StreamsPackAndUnpack) {
    Page p(R"(<body><script>
        const of = (bytes, size) => new ReadableStream({ start(c) { for (let i = 0; i < bytes.length; i += size) c.enqueue(bytes.slice(i, i + size)); c.close(); } });
        const all = async s => new Uint8Array(await new Response(s).arrayBuffer());
        const why = async f => { try { await f(); return 'fine'; } catch (e) { return e.name; } };
        const un = (bytes, format, size = 1e9) => all(of(bytes, size).pipeThrough(new DecompressionStream(format)));
        (async () => {
          const out = [];
          // Longer than a piece of what comes out, both ways, and a byte at a time.
          const long = new Uint8Array(300000).map((_, i) => (i * i >> 7) & 255);
          for (const format of ['gzip', 'deflate', 'deflate-raw']) {
            const packed = await all(of(long, 70000).pipeThrough(new CompressionStream(format)));
            const back = await un(packed, format, 5000);
            out.push(packed.length < long.length, back.length === long.length && back.every((b, i) => b === long[i]));
          }
          const hello = new Uint8Array([120,156,203,72,205,201,201,7,0,6,44,2,21]);   // zlib's own
          out.push(new TextDecoder().decode(await un(hello, 'deflate', 1)));
          const none = await all(of(new Uint8Array(0), 1).pipeThrough(new CompressionStream('gzip')));
          out.push((await un(none, 'gzip')).length);
          // Not such data, cut short, something after it, not bytes, no such format.
          out.push(await why(() => un(new Uint8Array(50).fill(7), 'gzip')), await why(() => un(hello.slice(0, 8), 'deflate')),
                   await why(() => un(new Uint8Array([...hello, 1]), 'deflate')), await why(() => un(new Uint8Array([...hello, 1]), 'deflate', 1)),
                   await why(() => un(new Uint8Array(0), 'gzip')),
                   await why(() => all(new ReadableStream({ start(c) { c.enqueue('text'); c.close(); } }).pipeThrough(new CompressionStream('gzip')))),
                   await why(() => new DecompressionStream('zip')));
          // A response made of a stream: once, and its copy.
          const r = new Response(new Blob(['text']).stream()), copy = r.clone();
          out.push(await r.text(), r.bodyUsed, await copy.text(), await why(() => r.text()), await why(() => new Response(new ReadableStream({ start(c) { c.enqueue(5); } })).text()));
          console.log(out.join(' '));
        })();
        </script>)");
    for (int i = 0; i < 40 && p.console.empty(); ++i) p.script->tick();
    EXPECT_EQ(p.console, "log:true true true true true true hello 0 TypeError TypeError TypeError TypeError TypeError TypeError TypeError text true text TypeError TypeError\n") << p.console;
}

TEST(Script, TextStreamsEncodeAndDecode) {
    // React Router's single fetch: new ReadableStream(...).pipeThrough(new TextEncoderStream()).
    Page p(R"(<body><script>
        const out = [];
        (async () => {
          const bytes = new ReadableStream({ start(c) { c.enqueue('hé'); c.enqueue('llo'); c.close(); } }).pipeThrough(new TextEncoderStream());
          const chunks = [];
          for await (const b of bytes) chunks.push(b);
          out.push(chunks.map(b => b.length).join('+'));
          // Back, with a character split across chunks.
          const all = new Uint8Array([...chunks[0], ...chunks[1]]);
          const text = new ReadableStream({ start(c) { c.enqueue(all.slice(0, 2)); c.enqueue(all.slice(2)); c.close(); } }).pipeThrough(new TextDecoderStream());
          let s = '';
          for await (const t of text) s += t;
          out.push(s, new TextEncoderStream().encoding);
          console.log(out.join(' '));
        })();
        </script>)");
    for (int i = 0; i < 5; ++i) p.script->tick();
    EXPECT_EQ(p.console, "log:3+3 h\u00e9llo utf-8\n") << p.console;
}

TEST(Script, TheRootsClientSizeIsTheViewports) {
    Page p(R"(<body><div style='height:5000px'></div><script>
        const r = document.documentElement;
        console.log(r.clientHeight === innerHeight, r.clientWidth === innerWidth);
        </script>)");
    EXPECT_EQ(p.console, "log:true true\n") << p.console;
}

TEST(Script, OnHandlersRunOnce) {
    // Angular's $httpBackend nulls its request in onload: a second call threw.
    Page p(R"(<body><script>
        let aborts = 0, messages = 0;
        const c = new AbortController();
        c.signal.onabort = () => aborts++;
        c.abort();
        const a = new BroadcastChannel('t'), b = new BroadcastChannel('t');
        b.onmessage = () => messages++;
        a.postMessage(1);
        setTimeout(() => setTimeout(() => console.log(aborts, messages)));
        </script>)");
    for (int i = 0; i < 5; ++i) p.script->tick();
    EXPECT_EQ(p.console, "log:1 1\n") << p.console;
}

TEST(Script, ResponseBodiesAreStreamsAndSelectionIsThere) {
    // Tistory (Next.js) reads responses with body.getReader() and asks getSelection().
    Page p(R"(<body><script>
        (async () => {
          const r = new Response('hey');
          const reader = r.body.getReader();
          const first = await reader.read(), end = await reader.read();
          const sel = getSelection();
          sel.removeAllRanges();
          console.log(new TextDecoder().decode(first.value), end.done, r.bodyUsed, new Response(null).body,
                      sel.rangeCount, String(sel), document.getSelection() === sel);
        })();
        </script>)");
    for (int i = 0; i < 5; ++i) p.script->tick();
    EXPECT_EQ(p.console, "log:hey true true null 0  true\n") << p.console;
}

TEST(Script, FormsWithFilesKeepTheirBytes) {
    // A photo sent with a form went through text: each byte over 127 came out as two or more.
    Page p(R"(<body><form id=f><input name=t value=1><input type=file name=none><input type=file name=pics></form><script>
        (async () => {
          const all = Uint8Array.from({ length: 256 }, (_, i) => i);
          const f = new FormData();
          f.append('say "it"', 'one\ntwo');
          f.append('photo', new Blob([all], { type: 'image/png' }), '사진.png');
          f.append('plain', new Blob(['x']));
          f.append('empty', '');
          const r = new Response(f), type = r.headers.get('content-type'), raw = await r.clone().bytes();
          const back = await r.formData(), photo = back.get('photo'), got = await photo.bytes();
          console.log(back.get('say "it"') === 'one\r\ntwo', photo.name, photo.type, got.length, got.every((b, i) => b === i),
                      back.get('plain').name, back.get('plain').type, back.get('empty') === '', [...back.keys()].length);
          const mark = type.split('boundary=')[1], find = raw.length - (await new Response(new TextDecoder().decode(raw.slice(-mark.length - 6))).text()).length;
          console.log(new TextDecoder().decode(raw.slice(find)) === '--' + mark + '--\r\n');
          const req = new Request('https://example.org/', { method: 'POST', body: f });
          console.log((await (await req.formData()).get('photo').bytes()).length);
          const dt = new DataTransfer(); dt.items.add(new File(['abc'], 'a.txt', { type: 'text/plain' }));
          const el = document.getElementById('f'); el.pics.files = dt.files;
          console.log([...new FormData(el)].map(([k, v]) => k + ':' + (typeof v === 'string' ? v : v.name + '/' + v.size)).join(' '));
          console.log([...await new Response(new URLSearchParams('a=1&b=2')).formData()].join(' '));
          const no = async (b, t) => { try { await new Response(b, { headers: { 'content-type': t } }).formData(); return 'read'; } catch (e) { return e.name; } };
          console.log(await no('a=1', 'text/plain'), await no('--x\r\nhalf', 'multipart/form-data; boundary=x'), await no('', 'multipart/form-data'), await no('--x--', 'multipart/form-data; boundary=x'));
          f.set('photo', new File(['z'], 'kept.txt')); f.set('new', new Blob(['q']), 'n.bin');
          console.log([...f.keys()].indexOf('photo'), f.get('photo').name, f.get('new').name, f.get('new') instanceof File);
        })().catch((e) => console.log('failed', e));
        </script>)");
    for (int i = 0; i < 5; ++i) p.script->tick();
    EXPECT_EQ(p.console,
              "log:true 사진.png image/png 256 true blob application/octet-stream true 4\n"
              "log:true\nlog:256\nlog:t:1 none:/0 pics:a.txt/3\nlog:a,1 b,2\nlog:TypeError TypeError TypeError read\nlog:1 kept.txt n.bin true\n") << p.console;
}

TEST(Script, FilesChosenAreTheInputs) {
    // What the browser puts in with setFiles() is there for the page, as the person chose it.
    Page p(R"(<body><form id=f><input type=file name=pic id=pic required></form><script>
        const pic = document.getElementById('pic');
        console.log(pic.files.length, pic.value === '', pic.files === pic.files, pic.checkValidity());
        try { pic.value = 'x'; } catch (e) { console.log(e.name); }
        pic.onchange = async () => {
          const f = pic.files[0];
          console.log(pic.files.length, f instanceof File, f.name, f.type, f.lastModified, (await f.bytes()).join(), pic.value, pic.files === pic.files, pic.checkValidity());
          console.log(new FormData(document.getElementById('f')).get('pic') === f);
          pic.value = '';
          console.log(pic.files.length, pic.value === '');
        };
        </script>)");
    const Node* pic = p.byId("pic");
    p.forms.setFiles(pic, {{"고양이.png", "image/png", 1234, std::make_shared<const std::string>(std::string("\x89P\0\xff", 4))}});
    p.script->change(const_cast<Node*>(pic));
    for (int i = 0; i < 5; ++i) p.script->tick();
    EXPECT_EQ(p.console, "log:0 true true false\nlog:InvalidStateError\n"
                         "log:1 true 고양이.png image/png 1234 137,80,0,255 C:\\fakepath\\고양이.png true true\nlog:true\nlog:0 true\n") << p.console;
    EXPECT_TRUE(p.forms.files(pic).empty());
}

TEST(Script, DatasetIsADOMStringMap) {
    Page p(R"(<body data-x-y=1><script>
        console.log(document.body.dataset instanceof DOMStringMap, document.body.dataset.xY);
        </script>)");
    EXPECT_EQ(p.console, "log:true 1\n") << p.console;
}

TEST(Script, TextDecoderKnowsEucKr) {
    Page p(R"(<body><script>
        const d = new TextDecoder('ks_c_5601-1987');
        console.log(d.encoding, d.decode(new Uint8Array([0xC7, 0xD1, 0xB1, 0xDB])));
        </script>)");
    EXPECT_EQ(p.console, "log:euc-kr \xED\x95\x9C\xEA\xB8\x80\n") << p.console;
}

TEST(Script, CompareDocumentPosition) {
    Page p(R"(<body><div id=a><span id=b></span></div><p id=c></p><script>
        const a = document.getElementById('a'), b = document.getElementById('b'), c = document.getElementById('c');
        console.log(a.compareDocumentPosition(b), b.compareDocumentPosition(a), a.compareDocumentPosition(c), c.compareDocumentPosition(b),
                    a.compareDocumentPosition(a), a.compareDocumentPosition(document.createElement('i')) & 1);
        </script>)");
    EXPECT_EQ(p.console, "log:20 10 4 2 0 1\n") << p.console;
}

TEST(Script, SplitTextMediaErrorJavaAndGenericSplice) {
    Page p(R"(<body><p id=p>hello world</p><script>
        const t = document.getElementById('p').firstChild;
        const rest = t.splitText(5);
        const like = { 0: 'a', 1: 'b', 2: 'c', length: 3 };
        const gone = Array.prototype.splice.call(like, 1, 1, 'x', 'y');
        console.log(t.data + '|' + rest.data, document.getElementById('p').childNodes.length, rest.wholeText,
                    MediaError.MEDIA_ERR_NETWORK, navigator.javaEnabled(), gone.join(), like.length, like[1] + like[2] + like[3]);
        </script>)");
    EXPECT_EQ(p.console, "log:hello| world 2 hello world 2 false b 4 xyc\n") << p.console;
}

TEST(Script, SvgInterfacesAndCheckVisibility) {
    Page p(R"(<body><svg><a><path/></a><linearGradient/></svg><div id=h style="display:none"><b id=b></b></div><i id=i></i><script>
        const a = document.querySelector('svg a'), path = document.querySelector('path'), lg = document.querySelector('linearGradient');
        console.log(a instanceof SVGAElement, path instanceof SVGGeometryElement, path instanceof SVGGraphicsElement,
                    lg instanceof SVGGradientElement, document.querySelector('svg') instanceof SVGSVGElement,
                    document.getElementById('b').checkVisibility(), document.getElementById('i').checkVisibility());
        </script>)");
    EXPECT_EQ(p.console, "log:true true true true true false true\n") << p.console;
}

TEST(Script, TheBrowsersOwnFunctionsLookNative) {
    // Libraries tell a built-in from a polyfill by its text (and replace a "polyfill").
    Page p(R"(<body><script>
        console.log(/native code/.test(String(fetch)), /native code/.test(String(URL)), /native code/.test(Function.prototype.toString.call(DOMParser)),
                    String(function mine() { return 1; }));
        </script>)");
    EXPECT_EQ(p.console, "log:true true true function mine() { return 1; }\n") << p.console;
}

TEST(Script, ScopeIsTheElementAskedOf) {
    // jQuery's find('> .x') is querySelectorAll(':scope > .x'); weather.go.kr's tabs.
    Page p(R"(<body><div id=a><p class=x id=p1><span class=x></span></p></div><script>
        const a = document.getElementById('a');
        console.log(a.querySelectorAll(':scope > .x').length, a.querySelectorAll(':scope .x').length, document.querySelectorAll(':scope').length,
                    document.querySelector(':scope').nodeName, a.matches(':scope'), document.getElementById('p1').matches(':scope > p'));
        </script>)");
    EXPECT_EQ(p.console, "log:1 2 1 HTML true false\n") << p.console;
}

TEST(Script, DomParserReadsXmlInItsNamespaces) {
    // OpenLayers' WMTS capabilities: elements by namespace and local name.
    Page p(R"(<body><script>
        const x = '<?xml version="1.0"?><Capabilities xmlns="http://www.opengis.net/wmts/1.0" xmlns:ows="http://www.opengis.net/ows/1.1">' +
                  '<ows:Title>T &amp; U</ows:Title><Contents><Layer a="1"/><![CDATA[<raw>]]></Contents></Capabilities>';
        const d = new DOMParser().parseFromString(x, 'application/xml');
        const r = d.documentElement, t = r.firstElementChild;
        console.log(r.nodeName, r.localName, r.namespaceURI, t.nodeName, t.localName, t.prefix, t.namespaceURI, t.textContent,
                    d.getElementsByTagNameNS('http://www.opengis.net/wmts/1.0', 'Layer').length, d.getElementsByTagName('ows:Title').length,
                    r.lastElementChild.textContent,
                    new DOMParser().parseFromString('<a><b></a>', 'text/xml').documentElement.nodeName);
        </script>)");
    EXPECT_EQ(p.console, "log:Capabilities Capabilities http://www.opengis.net/wmts/1.0 ows:Title Title ows http://www.opengis.net/ows/1.1 T & U 1 1 <raw> parsererror\n")
        << p.console;
}

TEST(Script, AnImagesSizeAndDecode) {
    // drawImage(img, 0, 0, img.width, img.height, ...): its own size when not in the page.
    Page p(R"(<body><img id=a width=40><script>
        const i = new Image();
        console.log(i.width, i.height, document.getElementById('a').width);
        i.width = 7;
        console.log(i.getAttribute('width'));
        new Image().decode().then(() => console.log('wrong'), e => console.log('no src:', e.name));
        </script>)");
    EXPECT_EQ(p.console, "log:0 0 300\nlog:7\nlog:no src: EncodingError\n") << p.console;   // (the test host's rects are 300 wide)
}

TEST(Script, UrlHostsInPunycodeAndALiveForEach) {
    // core-js's URL check: it puts in its own (slow) URL where these fail.
    Page p(R"(<body><script>
        const u = new URL('b?a=1&b=2&c=3', 'https://a'), seen = [];
        u.searchParams.forEach((v, k) => { u.searchParams.delete('b'); seen.push(k + v); });
        console.log(new URL('https://тест').host, new URL('https://münchen.de/x').hostname, new URL('https://a.com').host, seen.join());
        </script>)");
    EXPECT_EQ(p.console, "log:xn--e1aybc xn--mnchen-3ya.de a.com a1,c3\n") << p.console;
}

TEST(Script, UrlPartsPercentEncodedAsChromeDoes) {
    Page p(R"(<body><script>
        const u = new URL('https://a.com/p a/"q"/{x}/한/😀?s t=ü&k="v"#f g`');
        console.log(u.pathname, u.search, u.hash);
        const v = new URL('https://a.com/plain/path?x=1#y');
        v.pathname = '/new path'; v.hash = 'h h';
        console.log(v.href);
        </script>)");
    EXPECT_EQ(p.console, "log:/p%20a/%22q%22/%7Bx%7D/%ED%95%9C/%F0%9F%98%80 ?s%20t=%C3%BC&k=%22v%22 #f%20g%60\n"
                         "log:https://a.com/new%20path?x=1#h%20h\n") << p.console;
}

TEST(Script, ALinkToASheetAlreadyHereLoads) {
    // React's stylesheet resources: a <link> put in for a sheet a preload fetched, and
    // nothing shown until its "load" (toss.im).
    Page p(R"(<head></head><body><script>
        const l = document.createElement('link');
        l.rel = 'stylesheet'; l.href = 'https://example.org/here.css';
        l.onload = () => console.log('here');
        const m = document.createElement('link');
        m.rel = 'stylesheet'; m.href = 'https://example.org/away.css';
        m.onload = () => console.log('away');
        document.head.append(l, m);
        console.log('appended');
        </script>)");
    EXPECT_EQ(p.console, "log:appended\n") << p.console;   // a task later, not inside append
    EXPECT_TRUE(p.script->busy());
    p.script->tick();
    EXPECT_EQ(p.console, "log:appended\nlog:here\n") << p.console;
    p.script->sheetLoaded("https://example.org/away.css", true);   // one still coming: when it comes
    EXPECT_EQ(p.console, "log:appended\nlog:here\nlog:away\n") << p.console;
}

TEST(Script, AStylePreloadHearsItsSheetCome) {
    // loadCSS (samsung.com/sec): <link rel=preload as=style onload="this.rel='stylesheet'">.
    Page p(R"(<head><link id=l rel=preload as=style href="https://example.org/a.css" onload="this.onload=null;this.rel='stylesheet'">
        <link id=m rel=preload as=script href="https://example.org/a.css"></head><body><script>
        document.getElementById('m').onload = () => console.log('wrong one');
        </script>)");
    p.script->sheetLoaded("https://example.org/a.css", true);
    std::string rel;
    std::vector<const Node*> todo{p.doc->root()};
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (const std::string* id = n->attr("id"); id && *id == "l") rel = *n->attr("rel");
        for (const Node* k : n->children) todo.push_back(k);
    }
    EXPECT_EQ(rel, "stylesheet");
    EXPECT_EQ(p.console, "") << p.console;
}

TEST(Script, DomMatrix) {
    Page p(R"(<body><script>
        const m = new DOMMatrix('translate(10px, 20px) scale(2)');
        const p = m.transformPoint(new DOMPoint(1, 1));
        const inv = m.inverse().transformPoint(p);
        const r = new DOMMatrix().rotate(90);
        console.log(String(m), p.x, p.y, Math.round(inv.x), Math.round(inv.y), m.is2D, new DOMMatrix().isIdentity,
                    Math.round(r.b), new DOMMatrix([1, 0, 0, 1, 5, 6]).multiply(new DOMMatrix([2, 0, 0, 2, 0, 0])).e,
                    DOMMatrix.fromMatrix({ a: 3, d: 3 }).a);
        </script>)");
    EXPECT_EQ(p.console, "log:matrix(2, 0, 0, 2, 10, 20) 12 22 1 1 true true 1 5 3\n") << p.console;
}

TEST(Script, TokenListsOverOtherAttributes) {
    Page p(R"(<body><iframe id=f sandbox="allow-scripts allow-same-origin"></iframe><a id=a rel="noopener"></a><script>
        const f = document.getElementById('f'), a = document.getElementById('a');
        f.sandbox.add('allow-popups');
        a.relList.toggle('noreferrer');
        console.log(f.sandbox.toString(), f.sandbox.length, f.sandbox[1], f.sandbox.contains('allow-scripts'), a.rel, f.allow === '');
        </script>)");
    EXPECT_EQ(p.console, "log:allow-scripts allow-same-origin allow-popups 3 allow-same-origin true noopener noreferrer true\n") << p.console;
}

TEST(Script, DatesInTheirTimeZones) {
    // The Verge renders New York times on the server; hydrating with another zone's text
    // made React throw the page away (#418).
    Page p(R"(<body><script>
        const d = new Date(Date.UTC(2026, 10, 12, 18, 5, 0)), summer = new Date(Date.UTC(2026, 6, 1, 12, 0, 0));
        const f = (o, x = d) => new Intl.DateTimeFormat('en-US', o).format(x);
        console.log([f({ month: 'long', day: 'numeric', year: 'numeric', timeZone: 'America/New_York' }),
                     f({ hour: 'numeric', minute: '2-digit', timeZone: 'America/New_York', timeZoneName: 'short' }),
                     f({ hour: 'numeric', minute: '2-digit', timeZone: 'America/New_York', timeZoneName: 'short' }, summer),
                     f({ hour: 'numeric', minute: '2-digit', timeZone: 'Europe/Berlin' }, summer),
                     f({ hour: 'numeric', timeZone: 'Australia/Sydney' }), f({ day: 'numeric', timeZone: 'Asia/Seoul' }),
                     d.toLocaleTimeString('en-US', { timeZone: 'UTC' }), d.toLocaleString('en-US', { timeZone: 'UTC' })].join(' | '));
        </script>)");
    EXPECT_EQ(p.console, "log:November 12, 2026 | 1:05 PM EST | 8:00 AM EDT | 2:00 PM | 5 AM | 13 | 6:05:00 PM | 11/12/2026, 6:05:00 PM\n") << p.console;
}

TEST(Script, FrameDocumentsAttrNodesAndSmallGlobals) {
    Page p(R"(<body><iframe id=f></iframe><a id=a href="/x" title="t"></a><script>
        const f = document.getElementById('f'), d = f.contentWindow.document.open();
        d.write('<p>hi</p>');
        d.close();
        const a = document.getElementById('a'), n = a.getAttributeNode('title');
        n.value = 'u';
        console.log(!!f.contentDocument.body, f.contentDocument === d, a.getAttribute('title'), a.getAttributeNode('nope'),
                    typeof IntersectionObserverEntry, Notification.permission);
        const w = f.contentWindow;
        console.log(typeof w.Element.prototype.attachShadow, typeof w.Array, w.self === w, w.parent === window, w.document === d);
        </script>)");
    EXPECT_EQ(p.console, "log:true true u null function denied\nlog:function function true true true\n") << p.console;
}

TEST(Script, DocumentWriteIsOneStreamPerScript) {
    // yes24's ad server writes a <script> tag in pieces.
    Page p(R"(<body><div id=d><script>
        var seen = [];
        document.write('<script type=');
        document.write("'");
        document.write("text/javascript'>seen.push('ran');");
        document.write('</scr' + 'ipt><b>bold</b>');
        </script></div><script>console.log(seen.join(), document.querySelector('#d b').textContent, document.querySelectorAll('#d script').length);</script>)");
    EXPECT_EQ(p.console, "log:ran bold 2\n") << p.console;
}

TEST(Script, NavigatorPluginsAreThereAndEmpty) {
    Page p(R"(<body><script>
        console.log(navigator.plugins.length, navigator.mimeTypes.length, navigator.plugins.namedItem('x'), [...navigator.plugins].length, navigator.pdfViewerEnabled);
        </script>)");
    EXPECT_EQ(p.console, "log:0 0 null 0 false\n") << p.console;
}

TEST(Script, SvgAttributesKeepTheirCase) {
    Page p(R"(<body><svg id=s></svg><div id=d></div><script>
        const s = document.getElementById('s'), d = document.getElementById('d');
        s.setAttribute('viewBox', '0 0 24 24');
        d.setAttribute('DATA-X', '1');
        console.log(s.getAttributeNames().join(), s.getAttribute('viewBox'), s.hasAttribute('viewbox'), d.getAttributeNames().join(), d.getAttribute('data-X'));
        </script>)");
    EXPECT_EQ(p.console, "log:id,viewBox 0 0 24 24 false id,data-x 1\n") << p.console;
}

TEST(Script, DocumentAllIsHTMLDDA) {
    Page p(R"(<body><p id=x name=n></p><script>
        const u = undefined;
        console.log(typeof document.all, !document.all, document.all == null, document.all === undefined,
                    !u && u !== document.all, document.all.length > 3, document.all.x === document.getElementById('x'),
                    document.all('x') === document.all.namedItem('x'), document.all[0].tagName);
        </script>)");
    EXPECT_EQ(p.console, "log:undefined true true false true true true true HTML\n") << p.console;
}

TEST(Script, NamespacedAttributes) {
    Page p(R"(<body><svg><use id=u></use></svg><script>
        const u = document.getElementById('u');
        u.setAttributeNS('http://www.w3.org/1999/xlink', 'xlink:href', '#a');
        console.log(u.getAttribute('xlink:href'), u.getAttributeNS('http://www.w3.org/1999/xlink', 'href'), u.hasAttributeNS(null, 'href'));
        u.removeAttributeNS('http://www.w3.org/1999/xlink', 'href');
        console.log(u.hasAttribute('xlink:href'));
        </script>)");
    EXPECT_EQ(p.console, "log:#a #a true\nlog:false\n") << p.console;
}

TEST(Script, IntlLocaleAndComputedDefaults) {
    Page p(R"(<body><p id=p></p><script>
        const l = new Intl.Locale('ko-kr-u-ca-gregory', { hourCycle: 'h23' });
        const cs = getComputedStyle(document.getElementById('p'));
        console.log(l.language, l.region, l.baseName, l.calendar, l.hourCycle, String(l), new Intl.Locale('en').maximize().baseName,
                    cs.content, typeof cs.cursor, cs.getPropertyValue('pointer-events'));
        </script>)");
    EXPECT_EQ(p.console, "log:ko KR ko-KR gregory h23 ko-KR-u-ca-gregory-hc-h23 en-Latn-US normal string auto\n") << p.console;
}

TEST(Script, MetaContentReflects) {
    Page p(R"(<head><meta name=x content="hello"></head><body><script>
        const m = document.querySelector('meta[name=x]');
        console.log(m.content, document.body.content);
        </script>)");
    EXPECT_EQ(p.console, "log:hello undefined\n") << p.console;
}

TEST(Script, StorageIsAnInterface) {
    Page p(R"(<body><script>
        localStorage.setItem('a', '1');
        console.log(localStorage instanceof Storage, sessionStorage instanceof Storage, localStorage.getItem('a'));
        </script>)");
    EXPECT_EQ(p.console, "log:true true 1\n") << p.console;
}

TEST(Script, ComputedStyleReadsTheHostLazily) {
    Page p(R"(<body><p id=block></p><span id=inline></span><script>
        const a = getComputedStyle(document.getElementById('block')), b = getComputedStyle(document.getElementById('inline'));
        console.log(a.display, b.display, a.backgroundColor, b.getPropertyValue('background-color'), a.content, a.getPropertyValue('nope') === '');
        </script>)");
    EXPECT_EQ(p.console, "log:block inline rgb(255, 0, 0) rgb(255, 0, 0) normal true\n") << p.console;
}

TEST(Script, JQueryOnlyPseudoClassesThrow) {
    Page p(R"(<body><a>x</a><script>
        const r = [];
        for (const sel of ['a:first', 'a:eq(0)', 'div:visible', 'a:hover', 'a:first-child'])
            try { document.querySelectorAll(sel); r.push('ok'); } catch (e) { r.push(e.name); }
        console.log(r.join(' '));
        </script>)");
    EXPECT_EQ(p.console, "log:SyntaxError SyntaxError SyntaxError ok ok\n") << p.console;
}

TEST(Script, NoModuleSaysModulesRun) {
    Page p(R"(<body><script>
        const s = document.createElement('script');
        console.log('noModule' in s, s.noModule, 'noModule' in document.createElement('div'));
        s.noModule = true;
        console.log(s.hasAttribute('nomodule'));
        </script>)");
    EXPECT_EQ(p.console, "log:true false false\nlog:true\n") << p.console;
}

TEST(Script, StyleSheetsListTheirRules) {
    // A <style>'s sheet has its rules, as text; a sheet a script fills has those.
    Page p(R"(<head><style>a { color: red } @media (min-width: 1px) { b { color: blue } } i{}</style><style id=e></style></head><body><script>
        const s = document.styleSheets[0];
        const e = document.getElementById('e').sheet;
        e.insertRule('p { margin: 0 }', 0);
        console.log(s.cssRules.length, s.cssRules[0].cssText, s.href, e.cssRules.length, e.cssRules[0].cssText);
        </script>)");
    EXPECT_EQ(p.console, "log:3 a { color: red } null 1 p { margin: 0 }\n") << p.console;
}

TEST(Script, SlotChangeAtTheNextMicrotask) {
    // A slot hears slotchange when what's assigned to it changes (at the next microtask,
    // bubbling), not when nothing did; a component shows a part by it.
    Page p(R"(<body><div id=h><b slot=a>1</b></div><script>
        const h = document.getElementById('h');
        const root = h.attachShadow({mode: 'open'});
        const log = [];
        root.addEventListener('slotchange', e => log.push(e.target.name + ':' + e.target.assignedNodes().length + (e.bubbles ? 'b' : '')));
        root.innerHTML = '<slot name=a></slot><slot name=c></slot>';
        Promise.resolve().then(() => {
          log.push('|');
          const i = document.createElement('i'); i.slot = 'c'; h.append(i); h.append(document.createElement('u'));
        }).then(() => {
          log.push('|');
          h.querySelector('b').slot = 'c';
        }).then(() => { console.log(log.join(' ')); });
        </script>)");
    EXPECT_EQ(p.console, "log:a:1b | c:1b | a:0b c:2b\n") << p.console;
}

TEST(Script, CustomPropertiesKeepTheirCase) {
    // A second setProperty rewrote the attribute with the first one's name lowercased,
    // and var(--AirImage-height) no longer found it.
    Page p(R"JS(<body><div id=d style="height:var(--AirImage-height, 7px)"></div><script>
        const d = document.getElementById('d');
        d.style.setProperty('--AirImage-height', '40px');
        d.style.setProperty('--Other', 'x');
        d.style.setProperty('COLOR', 'red');
        console.log(d.getAttribute('style'), d.style.getPropertyValue('--AirImage-height'), d.style.getPropertyValue('--airimage-height') === '');
        d.style.removeProperty('--Other');
        console.log(d.getAttribute('style'));
        </script>)JS");
    EXPECT_EQ(p.console, "log:height: var(--AirImage-height, 7px); --AirImage-height: 40px; --Other: x; color: red; 40px true\n"
                         "log:height: var(--AirImage-height, 7px); --AirImage-height: 40px; color: red;\n") << p.console;
}

TEST(Script, ListFormatPartsAreElementsAndLiterals) {
    // wired.com swaps each element part for an author's link.
    Page p(R"JS(<body><script>
        const f = (o, l) => new Intl.ListFormat('en', o).format(l);
        console.log(new Intl.ListFormat('en').formatToParts(['A', 'B']).map(p => p.type[0] + '[' + p.value + ']').join(''));
        console.log(f({}, ['A', 'B', 'C']), '|', f({style: 'short'}, ['A', 'B']), '|', f({type: 'disjunction'}, ['A', 'B', 'C']), '|', f({type: 'unit', style: 'narrow'}, ['A', 'B']), '|', f({}, ['A']));
        </script>)JS");
    EXPECT_EQ(p.console, "log:e[A]l[ and ]e[B]\nlog:A, B, and C | A & B | A, B, or C | A B | A\n") << p.console;
}

TEST(Script, CheckedSelectorsGoByTheControls) {
    Page p(R"JS(<body><input type=checkbox id=c><input type=checkbox checked><select id=s><option>a<option selected>b</select><style id=st></style><script>
        const n = () => document.querySelectorAll('input:checked').length;
        const o = [n()];
        document.getElementById('c').checked = true; o.push(n());
        document.querySelectorAll('input')[1].checked = false; o.push(n(), document.getElementById('c').matches(':checked'));
        const st = document.getElementById('st'); st.sheet.insertRule('a{}', 0); o.push(st.sheet.cssRules.length);
        st.textContent = 'b{} c{}'; o.push(st.sheet.cssRules.length);
        console.log(...o);
        </script>)JS");
    EXPECT_EQ(p.console, "log:1 2 1 true 1 2\n") << p.console;
}

TEST(Script, ABoxHalfOn) {
    Page p(R"JS(<body><input type=checkbox id=c><script>
        const c = document.getElementById('c'), o = [c.indeterminate, c.matches(':indeterminate')];
        c.indeterminate = true; o.push(c.indeterminate, c.matches(':indeterminate'), c.checked);
        c.click(); o.push(c.indeterminate, c.checked);
        console.log(...o);
        </script>)JS");
    EXPECT_EQ(p.console, "log:false false true true false false true\n") << p.console;
}

// :user-invalid: nothing said of a field till it's been changed, or its form sent; nor after a reset.
TEST(Script, FieldsWrongOnlyOnceTheyreCome) {
    Page p(R"HTML(<body><form id=f><input id=a required><input id=b value=x required><button id=go></button></form><script>
        const say = () => console.log(['a', 'b'].map((i) => { const e = document.getElementById(i); return [e.matches(':invalid'), e.matches(':user-invalid'), e.matches(':user-valid')].map(Number).join(''); }).join(' '));
        say();
        document.getElementById('b').addEventListener('change', say);
        </script>)HTML");
    EXPECT_EQ(p.console, "log:100 000\n");
    p.console.clear();
    p.script->change(const_cast<Node*>(p.byId("b")));
    EXPECT_EQ(p.console, "log:100 001\n");
    p.console.clear();
    EXPECT_FALSE(p.script->submit(const_cast<Node*>(p.byId("f")), const_cast<Node*>(p.byId("go"))));
    const auto is = [&](const char* id, const char* what) { return controlState(what, p.byId(id), nullptr).value_or(false); };
    EXPECT_TRUE(is("a", "user-invalid"));
    EXPECT_TRUE(is("b", "user-valid"));
    p.script->reset(const_cast<Node*>(p.byId("f")));
    EXPECT_FALSE(is("a", "user-invalid"));
    EXPECT_TRUE(is("a", "invalid"));
}

TEST(Script, ElementsWithIdsAreGlobals) {
    Page p(R"JS(<body><div id=box>1</div><form name=login></form><div id=name>n</div><div id=Array></div><script>
        const o = [box.textContent, window.box === box, login.tagName, typeof nothing, 'box' in window, 'nothing' in window, typeof Array, typeof name];
        try { nothing2; } catch (e) { o.push(e.name); }
        box = 5; o.push(box, window.hasOwnProperty('box'), document.getElementById('box').textContent);
        var late = 3; o.push(late, window instanceof Window, window instanceof EventTarget, typeof window.addEventListener, Object.keys(window).includes('login'));
        console.log(...o);
        </script>)JS");
    EXPECT_EQ(p.console, "log:1 true FORM undefined true false function string ReferenceError 5 true 1 3 true true function false\n") << p.console;
}

TEST(Script, GetElementByIdKeepsUp) {
    Page p(R"JS(<body><p id=a>1</p><script>
        const t = id => { const e = document.getElementById(id); return e ? e.textContent : null; }, o = [t('a'), t('a'), t('b'), t('b')];
        const d = document.createElement('div'); d.innerHTML = '<p id=b>2</p>'; o.push(t('b')); document.body.append(d); o.push(t('b'));
        const first = document.createElement('p'); first.id = 'a'; first.textContent = '0'; document.body.prepend(first); o.push(t('a'));
        first.remove(); o.push(t('a')); document.getElementById('a').id = 'c'; o.push(t('a'), t('c')); d.innerHTML = ''; o.push(t('b'));
        d.innerHTML = '<i id=b>3</i>'; o.push(t('b')); document.body.innerHTML = '<b id=c>4</b>'; o.push(t('c'), t('b'));
        console.log(o.map(String).join(' '));
        </script>)JS");
    EXPECT_EQ(p.console, "log:1 1 null null null 2 0 1 null 1 null 3 4 null\n") << p.console;
}

TEST(Script, NamesComingLaterAreFound) {
    Page p(R"(<div id=h></div><script>
        const log = console.log, is = (k) => typeof window[k];
        log(is('one'), document.getElementById('one'));
        h.innerHTML = '<p id=one></p><form name=two></form>';
        log(is('one'), is('two'));
        const d = document.createElement('div'); d.innerHTML = '<b id=three></b>'; log(is('three'));
        h.append(d); log(is('three'), document.getElementById('three').tagName);
        const e = document.createElement('i'); h.append(e); e.id = 'four'; log(is('four'));
        e.setAttribute('id', 'five'); log(is('four'), is('five'));
        const c = h.cloneNode(true); c.id = 'six'; h.remove(); log(is('one')); document.body.append(c); log(is('one'), is('six'));
        </script>)");
    EXPECT_EQ(p.console, "log:undefined null\nlog:object object\nlog:undefined\nlog:object B\nlog:object\nlog:undefined object\nlog:undefined\nlog:object object\n");
}

// An image's load event comes once for its source, not again each time that picture comes
// back (another new Image() of it, answered from the cache): an onload that made another
// of the same picture ran twice as often each time round (jtbc.co.kr's page stalled).
// Media Source Extensions: a MediaSource given to a <video> by its URL opens a task later;
// what's appended to its SourceBuffer is buffered as its fragments' times say, for the
// buffer and the element, and the element loads as it comes.
TEST(Script, MediaSourceAppends) {
    const auto be = [](uint64_t v, int bytes) {
        std::string s;
        for (int i = bytes - 1; i >= 0; --i) s += static_cast<char>((v >> (8 * i)) & 0xFF);
        return s;
    };
    const auto box = [&](const char* type, const std::string& c) { return be(c.size() + 8, 4) + type + c; };
    const auto full = [&](int version, uint32_t flags) { return be(static_cast<uint64_t>(version), 1) + be(flags, 3); };
    const std::string init = box("ftyp", "iso5" + be(0, 4)) +
        box("moov", box("trak", box("tkhd", full(0, 3) + be(0, 8) + be(1, 4) + std::string(60, '\0')) +
                                    box("mdia", box("mdhd", full(0, 0) + be(0, 8) + be(1000, 4) + be(0, 8)))) +
                    box("mvex", box("trex", full(0, 0) + be(1, 4) + be(1, 4) + be(100, 4) + be(0, 8))));
    const auto fragment = [&](uint64_t base) {
        return box("moof", box("traf", box("tfhd", full(0, 0) + be(1, 4)) + box("tfdt", full(1, 0) + be(base, 8)) + box("trun", full(0, 0) + be(20, 4)))) +
               box("mdat", "xxxx");
    };
    const auto array = [](const std::string& b) {
        std::string out = "new Uint8Array([";
        for (const unsigned char c : b) out += std::to_string(c) + ",";
        return out + "])";
    };
    auto doc = parseHtml("<body><video id=v></video><script>var INIT = " + array(init) + ", A = " + array(fragment(0)) + ", B = " + array(fragment(5000)) + R"(;
        var out = [], v = document.getElementById('v'), ms = new MediaSource();
        var ranges = function(r) { var s = []; for (var i = 0; i < r.length; i++) s.push(r.start(i) + '-' + r.end(i)); return s.join(' ') || 'none'; };
        out.push(MediaSource.isTypeSupported('video/mp4; codecs="avc1.4d401f"') + ' ' + MediaSource.isTypeSupported('video/webm; codecs="vp9"'));
        ['loadedmetadata', 'durationchange', 'canplay'].forEach(function(e) { v.addEventListener(e, function() { out.push(e); }); });
        v.src = URL.createObjectURL(ms);
        out.push(ms.readyState + ' ' + v.src.slice(0, 5));
        ms.onsourceopen = function() {
          out.push('open ' + ms.readyState + ' ' + isNaN(ms.duration));
          var sb = ms.addSourceBuffer('video/mp4; codecs="avc1.4d401f"'), step = 0;
          out.push(ms.sourceBuffers.length + ' ' + (ms.sourceBuffers[0] === sb));
          sb.onupdateend = function() {
            step++;
            if (step === 1) { sb.appendBuffer(A); try { sb.appendBuffer(B); } catch (e) { out.push(e.name); } return; }
            if (step === 2) { out.push(ms.duration + ' ' + ranges(sb.buffered) + ' ' + v.readyState); sb.appendBuffer(B); return; }
            out.push(ranges(sb.buffered) + ' / ' + ranges(v.buffered));
            ms.endOfStream();
            out.push(ms.readyState + ' ' + ms.duration);
            setTimeout(function() { console.log('got ' + out.join('; ')); }, 0);
          };
          sb.appendBuffer(INIT);
        };
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 400 && console.find("got") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        script.tick();
    }
    // (The element's events are tasks after the buffer's: loadedmetadata after the second
    // updateend. The last two were posted before the timer was set, and run before it.)
    EXPECT_NE(console.find("got true false; closed blob:; open open true; 1 true; InvalidStateError; Infinity 0-2 4; durationchange; loadedmetadata; "
                           "0-2 5-7 / 0-2 5-7; ended 7; canplay; durationchange\n"),
              std::string::npos)
        << console;
    EXPECT_EQ(script.mediaSource("blob:nothing"), nullptr);
}

// Encrypted Media Extensions with Clear Key: what's refused, and a key asked for, given and
// passed on to the player's side.
TEST(Script, ClearKeyGivesAnElementItsKeys) {
    auto doc = parseHtml(R"(<body><video id=v></video><script>
        var out = [], v = document.getElementById('v'), id = 'oaKjpKWmp6ipqqusra6vEA', k = 'ABEiM0RVZneImaq7zN3u_w';
        var text = function(b) { return new TextDecoder().decode(b); }, bytes = function(o) { return new TextEncoder().encode(JSON.stringify(o)); };
        var config = [{initDataTypes: ['cenc', 'keyids'], videoCapabilities: [{contentType: 'video/mp4; codecs="avc1.4d401f"'}]}];
        var fails = function(p) { return p.then(function() { return 'no error'; }, function(e) { return e.name; }); };
        (async function() {
          for (const s of ['com.widevine.alpha', 'com.microsoft.playready', 'org.w3.clearkey.x'])
            out.push(await fails(navigator.requestMediaKeySystemAccess(s, config)));
          out.push(await fails(navigator.requestMediaKeySystemAccess('org.w3.clearkey', [])));
          out.push(await fails(navigator.requestMediaKeySystemAccess('org.w3.clearkey', [{videoCapabilities: [{contentType: 'video/mp4; codecs="avc1.4d401f"', encryptionScheme: 'cbcs'}]}])));
          const access = await navigator.requestMediaKeySystemAccess('org.w3.clearkey', config);
          out.push(access.keySystem + ' ' + access.getConfiguration().sessionTypes);
          const keys = await access.createMediaKeys();
          await v.setMediaKeys(keys);
          out.push(v.mediaKeys === keys);
          out.push(await fails(document.createElement('video').setMediaKeys(keys)));
          const s = keys.createSession();
          out.push(await fails(s.update(bytes({keys: []}))));
          s.onmessage = async function(e) {
            out.push(e.messageType + ' ' + text(e.message) + ' ' + (s.sessionId.length > 0));
            out.push(await fails(s.update(bytes({keys: [{kty: 'oct', kid: id, k: 'AAAA'}]}))));
            s.onkeystatuseschange = async function() {
              s.onkeystatuseschange = null;
              const kid = Uint8Array.from(atob(id.replace(/-/g, '+').replace(/_/g, '/') + '=='), c => c.charCodeAt(0));
              out.push(s.keyStatuses.size + ' ' + s.keyStatuses.get(kid) + ' ' + s.keyStatuses.has(new Uint8Array(16)));
              console.log('given');
              s.closed.then(function(why) { out.push(why + ' ' + s.keyStatuses.size); console.log('got ' + out.join('; ')); });
              setTimeout(function() { s.close(); }, 30);
            };
            await s.update(bytes({keys: [{kty: 'oct', kid: id, k: k}], type: 'temporary'}));
          };
          await s.generateRequest('keyids', bytes({kids: [id]}));
          out.push(await fails(s.generateRequest('keyids', bytes({kids: [id]}))));
        })().catch(function(e) { console.log('got ' + e + ' after ' + out.join('; ')); });
        </script>)");
    std::string console, controls;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    host.media_control = [&controls](const Node*, const std::string& op, double value) {
        if (op == "keys") controls += std::to_string(static_cast<int>(value)) + " ";
    };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    const Node* video = nullptr;
    std::vector<const Node*> todo{doc->root()};
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (n->isHtml("video")) video = n;
        todo.insert(todo.end(), n->children.begin(), n->children.end());
    }
    std::vector<MediaKey> given;
    for (int i = 0; i < 600 && console.find("got") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        script.tick();
        if (given.empty()) given = script.mediaKeysOf(video);
    }
    EXPECT_NE(console.find("got NotSupportedError; NotSupportedError; NotSupportedError; TypeError; NotSupportedError; org.w3.clearkey temporary; true; "
                           "QuotaExceededError; InvalidStateError; "), std::string::npos) << console;
    EXPECT_NE(console.find("license-request {\"kids\":[\"oaKjpKWmp6ipqqusra6vEA\"],\"type\":\"temporary\"} true; "), std::string::npos) << console;
    EXPECT_NE(console.find("TypeError; 1 usable false; closed-by-application 0\n"), std::string::npos) << console;
    ASSERT_EQ(given.size(), 1u);
    EXPECT_EQ(given[0].id[0], 0xa1);
    EXPECT_EQ(given[0].key[15], 0xff);
    EXPECT_EQ(controls, "0 1 0 ");                       // set, given, closed
    EXPECT_TRUE(script.mediaKeysOf(video).empty());
}

// The camera: asked of the browser once for all who want it, let go of with the last track,
// and refused where the browser gives none.
TEST(Script, ACameraIsAskedForAndLetGoOf) {
    const char* const page = R"(<body><video id=v></video><script>
        var out = [], D = navigator.mediaDevices, name = function(e) { return e.name; };
        (async function() {
          out.push(await D.getUserMedia({audio: true}).catch(name));
          out.push(await D.getUserMedia({video: {facingMode: {exact: 'environment'}}}).catch(name));
          const got = await Promise.all([D.getUserMedia({video: true}), D.getUserMedia({video: true})]).catch(name);
          if (typeof got === 'string') return console.log('got ' + out.concat(got).join('; '));
          document.getElementById('v').srcObject = got[0];
          out.push(got[0] !== got[1] && got[0].getVideoTracks()[0].getSettings().width);
          got[0].getTracks()[0].stop();
          out.push(got[0].active + ' ' + got[1].active);
          got[1].getTracks()[0].stop();
          console.log('got ' + out.join('; '));
        })();
        </script>)";
    for (const bool has : {true, false}) {
        auto doc = parseHtml(page);
        std::string console, asked;
        PageScript::Host host;
        host.url = "https://example.org/page.html";
        host.base = host.url;
        host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
        host.media_control = [&asked](const Node*, const std::string& op, double value) { asked += op + std::to_string(static_cast<int>(value)) + " "; };
        bool wanted = false;
        if (has) {
            host.camera_open = [&] { asked += "open "; wanted = true; };
            host.camera_close = [&] { asked += "close "; };
        }
        PageScript script(*doc, host);
        script.run([](const std::string&) { return std::nullopt; });
        for (int i = 0; i < 400 && console.find("got") == std::string::npos; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            script.tick();
            if (std::exchange(wanted, false)) script.cameraSays("on", 640, 480);
        }
        EXPECT_EQ(console, has ? "got NotFoundError; OverconstrainedError; 640; false true\n" : "got NotFoundError; OverconstrainedError; NotAllowedError\n");
        EXPECT_EQ(asked, has ? "open camera1 close " : "");
    }
}

TEST(Script, ImageLoadFiresOncePerSource) {
    auto doc = parseHtml(R"(<body><img id=a src="r.png"><script>
        var A = 0, B = 0, C = 0;
        document.getElementById('a').onload = () => A++;
        const again = () => {
          const i = new Image();
          i.onload = () => { B++; const j = new Image(); j.onload = () => C++; j.src = 'r.png'; };
          i.src = 'r.png';
        };
        setTimeout(again, 1);
        setTimeout(again, 3);
        // Counted once both have come round (and a little longer, for any extra), then a
        // new source; each waits for what it's after, not a time (a slow run, ASan's,
        // had its timers all run before the pictures came).
        const counted = () => {
          if (B < 2 || C < 2) return setTimeout(counted, 1);
          setTimeout(() => {
            console.log('counts ' + A + ',' + B + ',' + C);
            document.getElementById('a').src = 'g.png';
            const after = () => A < 2 ? setTimeout(after, 1) : setTimeout(() => console.log('after ' + A), 4);
            after();
          }, 5);
        };
        setTimeout(counted, 1);
        </script>)");
    std::vector<std::string> asked;
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/dir/page.html";
    host.base = host.url;
    host.load_image = [&asked](const std::string& url, bool) { asked.push_back(url); };
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    // Whatever was asked for comes (from the cache), as often as it's asked; the page's own
    // <img> too, and its picture once more as for another of it.
    script.imageLoaded("https://example.org/dir/r.png", true);
    for (int i = 0; i < 3000 * kSlower && console.find("after ") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        script.tick();
        for (int round = 0; round < 20 && !asked.empty(); ++round) {
            std::vector<std::string> now;
            now.swap(asked);
            for (const std::string& url : now) {
                script.imageLoaded(url, true);
                script.imageLoaded(url, true);
            }
        }
    }
    EXPECT_NE(console.find("counts 1,2,2\n"), std::string::npos) << console;
    // A new source is a new load.
    EXPECT_NE(console.find("after 2\n"), std::string::npos) << console;
}

// An <img> put in after a picture came (by markup: not one a script gave a src) still has
// its load when its own picture comes; the page's <img>s are looked up again once it's changed.
TEST(Script, ImageLoadFindsImagesAddedSinceTheLast) {
    auto doc = parseHtml(R"(<body><img id=a src="a.png"><img id=a2 srcset="a.png 1x"><script>
        var got = [];
        document.getElementById('a').onload = () => got.push('a');
        document.getElementById('a2').onload = () => got.push('a2');
        setTimeout(() => {
          document.body.insertAdjacentHTML('beforeend', '<div><img id=c src="c.png"></div>');
          document.getElementById('c').onload = () => { got.push('c'); console.log('got ' + got.join()); };
        }, 1);
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/dir/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    script.imageLoaded("https://example.org/dir/a.png", true);
    // (Until c's own load has said so: a slow run takes several ticks to put c in.)
    for (int i = 0; i < 2000 * kSlower && console.find("got ") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        script.tick();
        script.imageLoaded("https://example.org/dir/c.png", true);
    }
    EXPECT_NE(console.find("got a,a2,c\n"), std::string::npos) << console;
}

// A style's values read back as browsers serialize them: numbers with their leading zero
// (TweenMax tells a browser without opacity by style.opacity not being "0.55" after
// cssText "opacity:.55", and took the old-IE filter path: jtbc.co.kr's page threw).
TEST(Script, StyleValuesReadBackSerialized) {
    Page p(R"(<body><a id=a>x</a><script>
        const s = document.getElementById('a').style;
        s.cssText = 'top:1px;opacity:.55;';
        console.log(s.opacity + '|' + s.top + '|' + s.cssText);
        s.transform = 'translate(-.5px, .25em) scale(1.5)';
        s.fontFamily = '"a .5b"';
        console.log(s.transform + '|' + s.fontFamily);
        </script>)");
    EXPECT_EQ(p.console, "log:0.55|1px|top: 1px; opacity: 0.55;\nlog:translate(-0.5px, 0.25em) scale(1.5)|\"a .5b\"\n");
}

// scrollWidth/Height reach as far as what's inside does, not past a descendant that clips
// its own (lotteon.com shows its menu's "more" button when the links overflow it).
TEST(Script, ScrollSizeReachesDescendants) {
    auto doc = parseHtml(R"(<body><div id=m data-r="100,0,200,50"><ul data-r="100,0,200,50"><li data-r="100,0,150,50"></li><li data-r="260,0,120,50"></li></ul>
        <div id=c data-r="100,0,50,50" data-clip=1><p data-r="100,0,900,90"></p></div></div>
        <script>console.log(document.getElementById('m').scrollWidth + ' ' + document.getElementById('m').scrollHeight + ' ' +
                            document.getElementById('c').scrollWidth + ' ' + document.getElementById('m').clientWidth)</script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    host.rect = [](const Node* n) -> std::optional<ElementRect> {
        const std::string* r = n->attr("data-r");
        if (!r) return std::nullopt;
        ElementRect e;
        std::sscanf(r->c_str(), "%f,%f,%f,%f", &e.x, &e.y, &e.w, &e.h);
        return e;
    };
    host.computed_style = [](const Node* n) {
        auto m = std::make_shared<std::unordered_map<std::string, std::string>>();
        (*m)["overflow"] = n->attr("data-clip") ? "hidden" : "visible";
        return std::shared_ptr<const std::unordered_map<std::string, std::string>>(m);
    };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    // m: its list's second link ends at 380 (280 from its left); not the clipped p's 900.
    // c: its own content, the p, 900 wide.
    EXPECT_EQ(console, "280 50 900 200\n");
}

// A sheet's rules say what they are, and a style rule its selector: react-native-web reads
// back its own empty "[stylesheet-group=...]{}" rules (zigbang.com's app stopped on
// undefined.split, and showed nothing it made).
TEST(Script, CssRulesHaveSelectorTextAndType) {
    Page p(R"(<head><style id=s>.x { color: red }</style></head><body><script>
        const sh = document.getElementById('s').sheet;
        sh.insertRule('[stylesheet-group="0"]{}', 0);
        sh.insertRule('@media (min-width: 1px) { .b { color: red } }', 1);
        const r = sh.cssRules;
        console.log(r[0].selectorText + '|' + r[0].type + '|' + r[1].type + '|' + r[1].selectorText);
        </script>)");
    EXPECT_EQ(p.console, "log:[stylesheet-group=\"0\"]|1|4|undefined\n");
}

// A script with a src that a page's script writes while the page is still being read runs
// before the page's next script, as a parser waits for it (nexon.com's ngb_head.js wrote
// <script src=ngb_headstart.js>, which defines what its next scripts use).
TEST(Script, WrittenScriptRunsBeforeTheNext) {
    auto doc = parseHtml(R"(<body><script>document.write('<script src="defs.js"><\/script><script>console.log("inline " + typeof Defs)<\/script>');</script>
        <script>console.log('next ' + typeof Defs)</script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    host.fetch_script = [](const std::string& url, const std::string&, bool, std::function<void(std::optional<std::string>)> done) {
        done(url == "https://example.org/defs.js" ? std::optional<std::string>("window.Defs = {};") : std::nullopt);
    };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    EXPECT_EQ(console, "inline object\nnext object\n");
}

TEST(Script, ResizeObserverEntryIsAClass) {
    Page p(R"(<body><script>console.log(typeof ResizeObserverEntry + ' ' + typeof ResizeObserverSize)</script>)");
    EXPECT_EQ(p.console, "log:function function\n");
}

// A style property by its CSS name too, as style["background-image"] (Swiper's lazy loader,
// through Dom7, set its slides' pictures so: nexon.com's banner stayed its placeholder).
TEST(Script, StylePropertiesByCssName) {
    Page p(R"(<body><div id=a></div><script>
        const s = document.getElementById('a').style;
        s['background-image'] = 'url("x.png")';
        s['margin-top'] = '5px';
        console.log(s.backgroundImage + '|' + s['margin-top'] + '|' + document.getElementById('a').getAttribute('style'));
        </script>)");
    EXPECT_EQ(p.console, "log:url(\"x.png\")|5px|background-image: url(\"x.png\"); margin-top: 5px;\n");
}

// What a script writes while the page is read is in the page as soon as it's whole, as a
// parser takes it in: kt.com's header wrote its menu's HTML and then filled it in.
TEST(Script, WrittenMarkupIsThereAtOnce) {
    Page p(R"(<body><div id=box><script>
        document.write('<ul id=menu><li>a</li></ul>');
        console.log('menu ' + !!document.getElementById('menu'));
        document.write('<p id=split');
        console.log('split early ' + !!document.getElementById('split'));
        document.write('>x</p><b id=after>y</b>');
        console.log('split ' + !!document.getElementById('split'));
        </script></div><script>
        const ids = [...document.getElementById('box').children].map(e => e.id || e.tagName).join(',');
        console.log(ids);
        </script>)");
    EXPECT_EQ(p.console, "log:menu true\nlog:split early false\nlog:split true\nlog:SCRIPT,menu,split,after\n");
}

// Written by a script in the head: what's the head's stays there, and from the first thing
// that isn't it's in the body, before what the page has there (Google's ad frames).
TEST(Script, WrittenInTheHeadGoesToTheBody) {
    Page p(R"X(<head><script id=w>
        document.open('text/html', 'replace');
        document.write('<!doctype html><html><head><style>p{}</style></head><body leftmargin=0><script>window.order = ["first"]<\/script><div id=ad>ad</div>');
        console.log(!!document.getElementById('ad'));
        document.write('<style id=late></style><script>order.push(document.getElementById("ad").parentNode.tagName)<\/script><i id=end></i>');
        document.close();
        </script><script id=n>document.write('<b id=second></b>'); document.write('<meta name=m>');</script></head><body><p id=own></p><script>
        const kids = (n) => [...n.children].map(e => e.id || e.tagName).join();
        console.log(order.join(), kids(document.head), '|', kids(document.body), document.body.getAttribute('leftmargin'));
        </script></body>)X");
    EXPECT_EQ(p.console, "log:true\nlog:first,BODY w,STYLE,n | SCRIPT,ad,late,SCRIPT,end,second,META,own,SCRIPT 0\n") << p.console;
}

// document.cookie keeps what scripts set, for the page's origin and path: a page that
// reads back the cookie it set (wavve.com, checking cookies work) found nothing and
// reloaded itself for ever.
TEST(Script, DocumentCookieKeepsWhatScriptsSet) {
    Page p(R"(<body><script>
        document.cookie = 'a=1; path=/';
        document.cookie = 'b=2; max-age=3600; path=/';
        document.cookie = 'c=3; path=/other';
        document.cookie = 'd=4; domain=elsewhere.com; path=/';
        console.log(document.cookie);
        document.cookie = 'a=; max-age=0; path=/';
        document.cookie = 'b=5; expires=Thu, 01 Jan 1970 00:00:00 GMT; path=/';
        console.log('[' + document.cookie + ']');
        </script>)");
    EXPECT_EQ(p.console, "log:a=1; b=2\nlog:[]\n");
}

// What tving.com's Next.js app needed before it would render: Intl's supportedLocalesOf on
// each of its constructors, navigator's properties redefinable, and all of console.
TEST(Script, IntlNavigatorConsoleBits) {
    Page p(R"(<body><script>
        const l = Intl.PluralRules.supportedLocalesOf(['en', 'ko']).length + ',' + Intl.ListFormat.supportedLocalesOf('en').length;
        Object.defineProperty(navigator, 'onLine', { get() { return false; }, configurable: true });
        console.clear(); console.group('g'); console.groupEnd(); console.table([1]); console.assert(true);
        console.log(l + '|' + navigator.onLine + '|' + navigator.cookieEnabled + '|' + typeof console.timeEnd);
        </script>)");
    EXPECT_NE(p.console.find("log:2,1|false|true|function"), std::string::npos) << p.console;
}

// An element's style and classList are the same object each time (el.style === el.style):
// a framework that kept one in its reactive state saw a change on each new one and rendered
// for ever (lguplus.com). classList's indices still follow the class attribute.
TEST(Script, StyleAndClassListAreTheSameObject) {
    Page p(R"(<body><div id=a class="x y"></div><script>
        const a = document.getElementById('a');
        const c = a.classList;
        a.className = 'z';
        console.log((a.style === a.style) + ',' + (c === a.classList) + ',' + a.classList[0] + ',' + a.classList[1] + ',' + a.classList.length);
        </script>)");
    EXPECT_EQ(p.console, "log:true,true,z,undefined,1\n");
}

// An element's attributes are a NamedNodeMap of Attrs, as DOMPurify checks (airbnb.co.kr's
// sanitizer threw on every element without the interface).
TEST(Script, AttributesAreANamedNodeMapOfAttrs) {
    Page p(R"(<body><div id=d title=t></div><script>
        const m = document.getElementById('d').attributes;
        console.log(m instanceof NamedNodeMap, m[0] instanceof Attr, m.length, m.getNamedItem('title').value, m.item(1).name,
                    m.item(5), typeof NamedNodeMap.prototype.getNamedItem);
        </script>)");
    EXPECT_EQ(p.console, "log:true true 2 t title null function\n") << p.console;
}

// A window nothing opened, in no frame: opener and frameElement are null, not missing
// (lguplus.com's "opener && ..." threw a ReferenceError).
TEST(Script, OpenerIsNull) {
    Page p(R"(<body><script>console.log(opener, frameElement, 'opener' in window);</script>)");
    EXPECT_EQ(p.console, "log:null null true\n") << p.console;
}

// el.attributes is live: React empties an element with
// for (c = el.attributes; c.length;) el.removeAttributeNode(c[0]), which never ended
// (baemin.com stopped for 12 s, till the watchdog).
TEST(Script, AttributesAreLive) {
    Page p(R"(<body><div id=d a=1 b=2></div><script>
        const d = document.getElementById('d');
        const c = d.attributes;
        let turns = 0;
        for (; c.length && turns < 10; ++turns) d.removeAttributeNode(c[0]);
        d.setAttribute('z', '9');
        console.log(turns, c.length, c[0].name, c.z.value, d.attributes === c);
        </script>)");
    EXPECT_EQ(p.console, "log:3 1 z 9 true\n") << p.console;
}

// Computed styles answer the grid and placement properties by their camel-case names too
// (gridTemplateAreas was undefined, and a page's .slice() on it threw).
TEST(Script, ComputedStyleHasGridNames) {
    Page p(R"(<body><div id=a></div><script>
        const c = getComputedStyle(document.getElementById('a'));
        console.log(['gridTemplateAreas', 'gridArea', 'gridColumn', 'justifyItems', 'placeItems', 'translate', 'scrollSnapType', 'cssFloat']
            .map(k => typeof c[k]).join(','));
        </script>)");
    EXPECT_EQ(p.console, "log:string,string,string,string,string,string,string,string\n") << p.console;
}

// A Range over text measures its part of the text's boxes (it was 0 by 0 everywhere).
TEST(Script, RangeMeasuresText) {
    Page p(R"(<body><p id=a>abcdefghij</p><p id=b>xy<i>z</i></p><script>
        const t = document.getElementById('a').firstChild;
        const r = document.createRange();
        r.setStart(t, 2); r.setEnd(t, 5);
        const b = r.getBoundingClientRect();
        const r2 = document.createRange();
        r2.selectNodeContents(document.getElementById('b'));
        console.log(b.x, b.y, b.width, b.height, r2.getClientRects().length, r2.getBoundingClientRect().width);
        </script>)");
    EXPECT_EQ(p.console, "log:30 20 30 16 2 100\n") << p.console;   // (characters 2 to 5 of 10, over 100px)
}

// A <video> plays through the browser: play() asks it, and resolves once it says it's
// playing; its state and events are what the browser says of it, in their order.
TEST(Script, VideoPlaysThroughTheBrowser) {
    Page p(R"(<body><video id=v src=a.mp4 loop></video><button id=b></button><script>
        const v = document.getElementById('v'), log = [];
        for (const t of ['play', 'playing', 'loadedmetadata', 'pause', 'ended', 'error'])
            v.addEventListener(t, () => log.push(t));
        console.log(v.paused, v.readyState, isNaN(v.duration), v.canPlayType('video/mp4'), v.canPlayType('application/vnd.apple.mpegurl') === '',
                    v.canPlayType('video/mp4; codecs="avc1.42E01E"'), v.loop, v.currentSrc);
        v.play().then(() => log.push('resolved'));
        document.getElementById('b').onclick = () => {
            console.log(log.join(), v.paused, v.readyState, v.duration, v.currentTime, v.videoWidth + 'x' + v.videoHeight);
            v.pause();
            v.currentTime = 4;
        };
        </script>)");
    Node* v = p.byId("v");
    p.script->tick();   // (loading takes a while: "play" is said by then)
    p.media[v] = PageScript::Host::MediaState{true, false, 10, 2.5, 320, 180};
    p.script->mediaEvent(v, "loadedmetadata");
    p.script->mediaEvent(v, "playing");
    for (int i = 0; i < 5; ++i) p.script->tick();
    p.script->click(p.byId("b"), 1, 1);
    EXPECT_EQ(p.console, "log:true 0 true maybe true probably true https://example.org/dir/a.mp4\n"
                         "log:play,loadedmetadata,playing,resolved false 4 10 2.5 320x180\n") << p.console;
    EXPECT_EQ(p.media_ops, "muted(0) volume(1) play(1) pause(0) seek(4) ");   // (its sound settings told before it plays)
}

// A new source for a playing <video autoplay> (dash.js between periods) plays once it's
// loaded: load() sets its autoplaying flag again.
TEST(Script, VideoAutoplaysAgainAfterLoad) {
    Page p(R"(<body><video id=v src=a.mp4 autoplay muted></video><button id=b></button><script>
        const v = document.getElementById('v');
        document.getElementById('b').onclick = () => { v.src = 'b.mp4'; v.load(); console.log(v.paused); };
        </script>)");
    Node* v = p.byId("v");
    p.script->mediaEvent(v, "autoplay");
    p.script->tick();
    p.script->mediaEvent(v, "playing");
    p.script->tick();
    p.media_ops.clear();
    p.script->click(p.byId("b"), 1, 1);
    p.script->mediaEvent(v, "autoplay");   // (the new one loaded)
    p.script->tick();
    EXPECT_EQ(p.console, "log:true\n") << p.console;
    EXPECT_NE(p.media_ops.find("load(0)"), std::string::npos) << p.media_ops;
    EXPECT_NE(p.media_ops.find("play(1)", p.media_ops.find("load(0)")), std::string::npos) << p.media_ops;
}

// A synchronous XMLHttpRequest has its answer when send() returns (jQuery's async: false);
// a cross-origin one the server doesn't allow throws NetworkError.
TEST(Script, SynchronousXhrWaitsForItsAnswer) {
    Page p(R"(<body><script>
        const x = new XMLHttpRequest();
        const seen = [];
        x.onreadystatechange = () => seen.push(x.readyState);
        x.open('GET', 'data.json', false);
        x.send();
        const y = new XMLHttpRequest();
        y.open('GET', 'https://api.other.test/closed', false);
        let thrown = 'none';
        try { y.send(); } catch (e) { thrown = e.name; }
        console.log(x.status, JSON.parse(x.responseText).name, seen.join(''), thrown, y.readyState);
        </script>)");
    EXPECT_EQ(p.console, "error:CORS: the server doesn't allow this page to read its response (no Access-Control-Allow-Origin) (https://api.other.test/closed)\n"
                         "log:200 x 1234 NetworkError 4\n") << p.console;
}

// IntersectionObserverEntry's fields are its prototype's, as polyfills check before they
// put their own observer in ours's place (lguplus.com's froze the page for 20 s).
TEST(Script, IntersectionObserverEntriesAreTheRealThing) {
    Page p(R"(<body><div id=d style="height:10px"></div><script>
        const io = new IntersectionObserver((es) => {
            const e = es[0];
            console.log('intersectionRatio' in IntersectionObserverEntry.prototype, e instanceof IntersectionObserverEntry, e.isIntersecting,
                        e.intersectionRatio, e.target.id);
        });
        io.observe(document.getElementById('d'));
        </script>)");
    for (int i = 0; i < 40 && p.console.empty(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        p.script->tick();
    }
    EXPECT_EQ(p.console, "log:true true true 1 d\n") << p.console;
}

// el.attributes is the same map each time, with the same Attr for an attribute, kept up
// to date as attributes come and go.
TEST(Script, AttributesAreTheSameMapEachTime) {
    Page p(R"(<body><div id=d title=t lang=ko></div><script>
        const d = document.getElementById('d');
        const m = d.attributes, title = m.title;
        d.setAttribute('title', 'u');
        d.removeAttribute('id');
        d.setAttribute('dir', 'rtl');
        const m2 = d.attributes;
        console.log(m === m2, m2.title === title, title.value, m2.length, m2[0].name, m2[2].name, m2.id, m2[3]);
        </script>)");
    EXPECT_EQ(p.console, "log:true true u 3 title dir undefined undefined\n") << p.console;
}

// Logical properties through element.style land in its style attribute (React writes
// style.insetInlineStart: airbnb.co.kr's tab icons kept their 0 and sat on their labels).
TEST(Script, StyleTakesLogicalProperties) {
    Page p(R"(<body><div id=d></div><script>
        const d = document.getElementById('d');
        d.style.insetInlineStart = '-50%';
        d.style.marginBlockEnd = '4px';
        d.style.webkitLineClamp = '2';
        d.style.strokeWidth = '3';
        console.log(d.getAttribute('style'), d.style.insetInlineStart, d.style['inset-inline-start']);
        </script>)");
    EXPECT_EQ(p.console, "log:inset-inline-start: -50%; margin-block-end: 4px; -webkit-line-clamp: 2; stroke-width: 3; -50% -50%\n") << p.console;
}

// Markup set into an SVG element is parsed in its namespace (airbnb.co.kr's icons, set
// through innerHTML, were HTML elements and drew nothing).
TEST(Script, SvgInnerHtmlMakesSvgElements) {
    Page p(R"(<body><svg id=s></svg><script>
        const s = document.getElementById('s');
        s.innerHTML = '<g fill="none"><path d="M2 16h28"></path></g>';
        s.insertAdjacentHTML('beforeend', '<circle r="3"></circle>');
        const r = document.createRange();
        r.selectNodeContents(s);
        const f = r.createContextualFragment('<rect/>');
        const d = document.createElement('div');
        d.innerHTML = '<p>x</p>';
        console.log(s.querySelector('path').namespaceURI, s.querySelector('circle').namespaceURI, f.firstChild.namespaceURI,
                    d.firstChild.namespaceURI, s.firstChild.tagName);
        </script>)");
    EXPECT_EQ(p.console, "log:http://www.w3.org/2000/svg http://www.w3.org/2000/svg http://www.w3.org/2000/svg "
                         "http://www.w3.org/1999/xhtml g\n") << p.console;
}

// Long slices share their string's characters; everything reads them as if copied.
TEST(Script, LongSlicesBehaveAsCopies) {
    Page p(R"(<body><script>
        let base = '';
        for (let i = 0; i < 400; ++i) base += String.fromCharCode(97 + i % 26);
        const a = base.slice(10), b = a.slice(5, 300), c = base.substring(400, 20), d = base.substr(-350, 320);
        let e = a.slice(0);
        e += '!';
        const m = /^q(r+)?s/.exec(b.slice(1));
        console.log(a.length, a[0], a.charCodeAt(1), b.length, b[0], b.slice(-1), c.length, c[0], d.length, d[0],
                    e.length, e.slice(-2), a.length, base.length, m && m[0], b === base.slice(15, 310), b + '' === b,
                    JSON.stringify(b).length, b.indexOf('z'), b.toUpperCase()[0]);
        </script>)");
    EXPECT_EQ(p.console, "log:390 k 108 295 p x 380 u 320 y 391 j! 390 400 qrs true true 297 10 P\n") << p.console;
}

// A rule's selectorText and cssText have no comments before them, and the selector comes
// back as a browser gives it (weather.go.kr's rules began with their comments).
TEST(Script, SelectorTextWithoutComments) {
    Page p(R"(<head><style>
        /* header
           comment */
        /* 말풍선 */
        .x .a,
        .y  /* mid */ .a { color: red }
        a[title="a,  b"] { color: blue }
        </style></head><body><script>
        const r = document.styleSheets[0].cssRules;
        console.log('[' + r[0].selectorText + '] [' + r[1].selectorText + '] ' + r[0].cssText.startsWith('.x'));
        </script>)");
    EXPECT_EQ(p.console, "log:[.x .a, .y .a] [a[title=\"a,  b\"]] true\n") << p.console;
}

// crypto.subtle: known answers (SHA-256 "abc"; HMAC-SHA256 of the quick brown fox; AES-CBC
// as `openssl enc` has it), a round trip through AES-GCM, and the errors pages see.
TEST(Script, WebCrypto) {
    auto doc = parseHtml(R"(<body><script>
        const hex = (b) => [...new Uint8Array(b)].map(x => x.toString(16).padStart(2, '0')).join('');
        const te = new TextEncoder();
        (async () => {
          const out = [];
          out.push(hex(await crypto.subtle.digest('SHA-256', te.encode('abc'))));
          const hk = await crypto.subtle.importKey('raw', te.encode('key'), { name: 'HMAC', hash: 'SHA-256' }, false, ['sign', 'verify']);
          const mac = await crypto.subtle.sign('HMAC', hk, te.encode('The quick brown fox jumps over the lazy dog'));
          out.push(hex(mac));
          out.push(await crypto.subtle.verify('HMAC', hk, mac, te.encode('The quick brown fox jumps over the lazy dog')));
          const key = await crypto.subtle.importKey('raw', new Uint8Array([...Array(16).keys()]), 'AES-CBC', true, ['encrypt', 'decrypt']);
          const iv = new Uint8Array([...Array(16).keys()].reverse());
          const ct = await crypto.subtle.encrypt({ name: 'AES-CBC', iv }, key, te.encode('hello webcrypto'));
          out.push(hex(ct));
          out.push(new TextDecoder().decode(await crypto.subtle.decrypt({ name: 'AES-CBC', iv }, key, ct)));
          out.push(key.algorithm.name + ' ' + key.algorithm.length + ' ' + key.type + ' ' + key.usages.join('+') + ' ' + (key instanceof CryptoKey));
          out.push(hex(await crypto.subtle.exportKey('raw', key)).length);
          const g = await crypto.subtle.generateKey({ name: 'AES-GCM', length: 256 }, false, ['encrypt', 'decrypt']);
          const giv = crypto.getRandomValues(new Uint8Array(12));
          const sealed = await crypto.subtle.encrypt({ name: 'AES-GCM', iv: giv, additionalData: te.encode('ad') }, g, te.encode('secret'));
          out.push(sealed.byteLength);
          out.push(new TextDecoder().decode(await crypto.subtle.decrypt({ name: 'AES-GCM', iv: giv, additionalData: te.encode('ad') }, g, sealed)));
          const bad = new Uint8Array(sealed); bad[0] ^= 1;
          try { await crypto.subtle.decrypt({ name: 'AES-GCM', iv: giv, additionalData: te.encode('ad') }, g, bad); out.push('opened'); } catch (e) { out.push(e.name); }
          try { await crypto.subtle.exportKey('raw', g); } catch (e) { out.push(e.name); }
          try { await crypto.subtle.importKey('raw', new Uint8Array(5), 'AES-CBC', false, ['encrypt']); } catch (e) { out.push(e.name); }
          try { await crypto.subtle.sign('HMAC', key, te.encode('x')); } catch (e) { out.push(e.name); }
          try { await crypto.subtle.digest('MD5', te.encode('x')); } catch (e) { out.push(e.name); }
          console.log('got ' + out.join('; '));
        })();
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 400 && console.find("got") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        script.tick();
    }
    EXPECT_EQ(console,
              "got ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad; "
              "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8; true; "
              "daee7f11c6a8cb772da2e16d5630dcc2; hello webcrypto; AES-CBC 128 secret encrypt+decrypt true; 32; "
              "22; secret; OperationError; InvalidAccessError; DataError; InvalidAccessError; NotSupportedError\n");
}

// crypto.subtle ECDH (chzzk.naver.com's live player asks for its stream through a P-256
// ECDH and AES-GCM "tunnel"): a shared secret as `openssl pkeyutl -derive` has it, keys in
// and out (jwk, spki, raw), both sides deriving one AES-GCM key, and the errors.
TEST(Script, WebCryptoEcdh) {
    auto doc = parseHtml(R"(<body><script>
        const hex = (b) => [...new Uint8Array(b)].map(x => x.toString(16).padStart(2, '0')).join('');
        const bytes = (h) => new Uint8Array(h.match(/../g).map(x => parseInt(x, 16)));
        const te = new TextEncoder();
        const s = crypto.subtle;
        (async () => {
          const out = [];
          const a = await s.importKey('jwk', { kty: 'EC', crv: 'P-256', x: 'B2wFuAO5rY0Y4mBKjsxAx1wJ45JOYJcqsfQ8ZV7WFLA', y: 'm1G949j1LGJ2sPGVHKXJFnnLGMVcNSD5C5P0cnzVgqc', d: 'm9OjD0zASLqjbMyiN08nC_adcI9QB7Lc5QLtUNQavnA' }, { name: 'ECDH', namedCurve: 'P-256' }, true, ['deriveBits']);
          const b = await s.importKey('spki', bytes('3059301306072a8648ce3d020106082a8648ce3d03010703420004de343d57f1f44bf12b097c38040b9d7b78f9f71a49aadf4b9ade3ace406f16d94c33a0b617ba171559fff46033151390e8ba06745800198a5104c5cc48bbd2de'), { name: 'ECDH', namedCurve: 'P-256' }, true, []);
          out.push(a.type + ' ' + b.type + ' ' + b.algorithm.name + ' ' + b.algorithm.namedCurve + ' ' + b.usages.length);
          out.push(hex(await s.deriveBits({ name: 'ECDH', public: b }, a, 256)));
          out.push(hex(await s.deriveBits({ name: 'ECDH', public: b }, a, 12)));
          out.push(hex(await s.exportKey('spki', b)) === '3059301306072a8648ce3d020106082a8648ce3d03010703420004de343d57f1f44bf12b097c38040b9d7b78f9f71a49aadf4b9ade3ace406f16d94c33a0b617ba171559fff46033151390e8ba06745800198a5104c5cc48bbd2de');
          out.push(hex(await s.exportKey('raw', b)) === '3059301306072a8648ce3d020106082a8648ce3d03010703420004de343d57f1f44bf12b097c38040b9d7b78f9f71a49aadf4b9ade3ace406f16d94c33a0b617ba171559fff46033151390e8ba06745800198a5104c5cc48bbd2de'.slice(52));
          out.push((await s.exportKey('jwk', a)).d === 'm9OjD0zASLqjbMyiN08nC_adcI9QB7Lc5QLtUNQavnA');
          const p = await s.generateKey({ name: 'ECDH', namedCurve: 'P-256' }, true, ['deriveKey']);
          const q = await s.generateKey({ name: 'ecdh', namedCurve: 'P-384' }, false, ['deriveKey', 'deriveBits']);
          const q2 = await s.generateKey({ name: 'ECDH', namedCurve: 'P-256' }, false, ['deriveKey']);
          out.push((await s.exportKey('raw', p.publicKey)).byteLength + ' ' + (await s.exportKey('raw', q.publicKey)).byteLength);
          const k1 = await s.deriveKey({ name: 'ECDH', public: q2.publicKey }, p.privateKey, { name: 'AES-GCM', length: 256 }, false, ['encrypt']);
          const k2 = await s.deriveKey({ name: 'ECDH', public: p.publicKey }, q2.privateKey, { name: 'AES-GCM', length: 256 }, false, ['decrypt']);
          const iv = new Uint8Array(12);
          const sealed = await s.encrypt({ name: 'AES-GCM', iv }, k1, te.encode('both sides'));
          out.push(new TextDecoder().decode(await s.decrypt({ name: 'AES-GCM', iv }, k2, sealed)) + ' ' + k1.algorithm.length);
          const tries = [
            () => s.importKey('raw', new Uint8Array(65), { name: 'ECDH', namedCurve: 'P-256' }, true, []),
            () => s.importKey('raw', bytes('3059301306072a8648ce3d020106082a8648ce3d03010703420004de343d57f1f44bf12b097c38040b9d7b78f9f71a49aadf4b9ade3ace406f16d94c33a0b617ba171559fff46033151390e8ba06745800198a5104c5cc48bbd2de'.slice(52)), { name: 'ECDH', namedCurve: 'P-999' }, true, []),
            () => s.deriveBits({ name: 'ECDH', public: b }, b, 256),
            () => s.deriveBits({ name: 'ECDH', public: q.publicKey }, p.privateKey, 256),
            () => s.deriveBits({ name: 'ECDH', public: b }, a, 512),
            () => s.exportKey('raw', p.privateKey),
            () => s.importKey('spki', bytes('3059301306072a8648ce3d020106082a8648ce3d03010703420004de343d57f1f44bf12b097c38040b9d7b78f9f71a49aadf4b9ade3ace406f16d94c33a0b617ba171559fff46033151390e8ba06745800198a5104c5cc48bbd2de'), { name: 'ECDH', namedCurve: 'P-256' }, true, ['deriveKey']),
          ];
          for (const t of tries) { try { await t(); out.push('ok'); } catch (e) { out.push(e.name); } }
          console.log('got ' + out.join('; '));
        })();
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 400 && console.find("got") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        script.tick();
    }
    EXPECT_EQ(console,
              "got private public ECDH P-256 0; "
              "862ac2d0d3d4dc52c36e5903eaed391f87794946b52f8a406e5e820c1f1b8649; "
              "8620; "
              "true; true; true; "
              "65 97; "
              "both sides 256; "
              "DataError; NotSupportedError; InvalidAccessError; InvalidAccessError; OperationError; InvalidAccessError; SyntaxError\n");
}

// crypto.subtle's PBKDF2, HKDF and ECDSA, and private keys as PKCS #8: what Chrome's engine
// answers to the same script (a signature of its among them).
TEST(Script, WebCryptoDerivesAndSigns) {
    auto doc = parseHtml(R"(<body><script>
        const hex = (b) => [...new Uint8Array(b)].map(x => x.toString(16).padStart(2, '0')).join('');
        const te = new TextEncoder(), s = crypto.subtle;
        (async () => {
          const out = [], text = te.encode('signed');
          const pw = await s.importKey('raw', te.encode('password'), 'PBKDF2', false, ['deriveBits', 'deriveKey']);
          const kdf = { name: 'PBKDF2', hash: 'SHA-256', salt: te.encode('salt'), iterations: 4096 };
          out.push(pw.type + ' ' + JSON.stringify(pw.algorithm) + ' ' + pw.extractable, hex(await s.deriveBits(kdf, pw, 256)));
          const aes = await s.deriveKey(kdf, pw, { name: 'AES-GCM', length: 128 }, true, ['encrypt']);
          out.push(hex(await s.exportKey('raw', aes)));
          const hk = await s.importKey('raw', te.encode('secret'), 'HKDF', false, ['deriveBits']);
          out.push(hex(await s.deriveBits({ name: 'HKDF', hash: 'SHA-1', salt: new Uint8Array(0), info: te.encode('info') }, hk, 400)));
          const pub = { kty: 'EC', crv: 'P-256', x: 'B2wFuAO5rY0Y4mBKjsxAx1wJ45JOYJcqsfQ8ZV7WFLA', y: 'm1G949j1LGJ2sPGVHKXJFnnLGMVcNSD5C5P0cnzVgqc' };
          const ec = { name: 'ECDSA', namedCurve: 'P-256' }, how = { name: 'ECDSA', hash: 'SHA-256' };
          const key = await s.importKey('jwk', { ...pub, d: 'm9OjD0zASLqjbMyiN08nC_adcI9QB7Lc5QLtUNQavnA' }, ec, true, ['sign']);
          const its = await s.importKey('jwk', pub, ec, true, ['verify']);
          const sig = new Uint8Array(await s.sign(how, key, text));
          out.push(sig.length, await s.verify(how, its, sig, text), await s.verify(how, its, sig, te.encode('other')), await s.verify(how, its, sig.slice(1), text));
          const known = Uint8Array.from('debc120674f9769ec99a158352baa5e25675f8a4d4dc9d9a0dfea0236f51b48b84cec1dce14327003046aa124d149986613a0d5ab4b7582d09605f6fe7d26409'.match(/../g), (x) => parseInt(x, 16));
          out.push(await s.verify(how, its, known, text));
          const der = await s.exportKey('pkcs8', key);
          out.push(hex(der));
          const again = await s.importKey('pkcs8', der, ec, true, ['sign']);
          out.push((await s.exportKey('jwk', again)).d);
          const pair = await s.generateKey({ name: 'ECDSA', namedCurve: 'P-521' }, false, ['sign', 'verify']);
          const long = await s.sign({ name: 'ECDSA', hash: 'SHA-512' }, pair.privateKey, text);
          out.push(pair.publicKey.usages.join() + ' ' + pair.privateKey.usages.join() + ' ' + long.byteLength + ' ' + await s.verify({ name: 'ECDSA', hash: 'SHA-512' }, pair.publicKey, long, text));
          const a = await s.generateKey({ name: 'ECDH', namedCurve: 'P-256' }, false, ['deriveKey']), b = await s.generateKey({ name: 'ECDH', namedCurve: 'P-256' }, false, ['deriveKey']);
          const via = async (me, you) => { const m = await s.deriveKey({ name: 'ECDH', public: you.publicKey }, me.privateKey, 'HKDF', false, ['deriveKey']);
            return hex(await s.exportKey('raw', await s.deriveKey({ name: 'HKDF', hash: 'SHA-256', salt: te.encode('s'), info: te.encode('i') }, m, { name: 'AES-GCM', length: 256 }, true, ['encrypt']))); };
          const one = await via(a, b);
          out.push(one.length + ' ' + (one === await via(b, a)));
          const tries = [
            () => s.importKey('raw', te.encode('x'), 'PBKDF2', true, ['deriveBits']),
            () => s.importKey('raw', te.encode('x'), 'PBKDF2', false, ['sign']),
            () => s.importKey('jwk', pub, ec, true, ['sign']),
            () => s.deriveBits({ ...kdf, iterations: 0 }, pw, 256),
            () => s.deriveBits(kdf, pw, 12),
            () => s.deriveBits(kdf, pw, null),
            () => s.deriveBits({ name: 'HKDF', hash: 'SHA-1', salt: new Uint8Array(0), info: new Uint8Array(0) }, hk, 8 * 20 * 255 + 8),
            () => s.sign(how, its, text),
            () => s.exportKey('pkcs8', its),
            () => s.importKey('pkcs8', new Uint8Array(40), ec, true, ['sign']),
            () => s.exportKey('raw', pw),
            () => s.generateKey(ec, true, ['verify']),
          ];
          for (const t of tries) { try { await t(); out.push('ok'); } catch (e) { out.push(e.name); } }
          console.log('got ' + out.join('; '));
        })().catch((e) => console.log('got ' + e));
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 2000 * kSlower && console.find("got") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        script.tick();
    }
    EXPECT_EQ(console,
              "got secret {\"name\":\"PBKDF2\"} false; "
              "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a; "
              "c5e478d59288c841aa530db6845c4c8d; "
              "8f2a97a436dfe1a9a308b184d436633ec6953d1cc15b43263f625a77c64a6a59c20c8143c5eaecb7e54f81b428b40df799ec; "
              "64; "
              "true; "
              "false; "
              "false; "
              "true; "
              "308187020100301306072a8648ce3d020106082a8648ce3d030107046d306b02010104209bd3a30f4cc048baa36ccca2374f270bf69d708f5007b2dce502ed50d41abe70a14403420004076c05b803b9ad8d18e2604a8ecc40c75c09e3924e60972ab1f43c655ed614b09b51bde3d8f52c6276b0f1951ca5c91679cb18c55c3520f90b93f4727cd582a7; "
              "m9OjD0zASLqjbMyiN08nC_adcI9QB7Lc5QLtUNQavnA; "
              "verify sign 132 true; "
              "64 true; "
              "SyntaxError; "
              "SyntaxError; "
              "SyntaxError; "
              "OperationError; "
              "OperationError; "
              "OperationError; "
              "OperationError; "
              "InvalidAccessError; "
              "InvalidAccessError; "
              "DataError; "
              "NotSupportedError; "
              "SyntaxError\n");
}

// crypto.subtle's RSA (OAEP, both kinds of signature, all key formats), and keys wrapped by
// others: what Chrome's engine answers to the same script. The key was made for this test.
TEST(Script, WebCryptoRsa) {
    auto doc = parseHtml(R"(<body><script>
        const P8 = 'MIIEvgIBADANBgkqhkiG9w0BAQEFAASCBKgwggSkAgEAAoIBAQDiiIpvXBiQB3kfjPmASupfxTSyh2bikTQGQSJxSaUJhtk41TfBQBSJ0Hp4NNLiypZ9UYqE' +
            'wMIe0AJT8kLZznXkyu8C5E8qi5AT5GdH5rGHQE6JvI+PBUdApUtu1CRnWJp4glX36tmnz+vJwH2X6QYGKnlhYuBYfa6oT0UioguZITb6dRQE8kF8SEBsGN2W' +
            '+upCq3UnvwmRXm12F2S6Vx0M5b3K2mfjJdW6GmIIcyfNWcjV/nCN9GdYx2gUe0IA9VHwMvadnJSdDdTmkIb4ifn9MwI0VT+0h6+llY7gWTBhN+x1L3JTSTbt' +
            'A/TRSmAHCctNZwSq3H7sUq6GYnrluh2pAgMBAAECggEAAhNC5GYFNhWRcR3tH7Uf/Ehd1RhbM45lufxxBLVqYQHWndgLMpakEYaixpTiTTBSrFt5v8FVzes1' +
            'KEB3BxCGgTXwNlgx1veQFnSQUybsf6sRxR6AeKyRVGjnPeDM5BL6WEoGYFbrD0fe9rpQFDsO4nHTapZZrInbNqDCRwDRxyFzuVmwsP97UQLWoALnJJ3QXFGX' +
            'uwY99zjaNcViQO4GM1x7M83hkyd6dYjrabBF0axwYGuivRCxt2craN5v9mpkxT1LeniG96wCb0WOuJXLb4LPxCGan/8+2D7oUx6PjmDnSRAH1t/wmUc63akU' +
            'ZRfywrZOsv6WWXkTAWPh9O3UYQKBgQD7CfG2iYc51HMC1Am1A6VdmThb3uuUozQ7s1djC9GxXCvkZSi7MClZ4HolOErB447WZIDrl8/WPavbQA/h/5oJzP7Z' +
            'V5WoxSD8qXAjtPcEjjrgkHVTpzUMtW1zc2kXSOQ9tBbBStpzsCCOhX/ByUTjNf0iVwkFHcIWGemHgiBqIQKBgQDnAp5RMjd2GKgJlX0oP1oJU9D+DTHom067' +
            '3J0jSXPUUFXUzF4ZM/Mbo0/G3gsUcL64TLVBt8HXeUi4yS9gtSVDSKVItNXbtxooVdxu7dxltn/EtZKHHKzVk64gbJ0WnaW/gUSnDYl6LVgr+rEroCywzeJF' +
            '+fJZiOGDmT0o+4sSiQKBgQCFWNboW01VTqB5FCDD4lfozAa/5j3FCpwoSi9VEWYljAxUmdd09zQ/5Zl8Q9aR/0pUX7aLbmycJM4w/GpzZc5w/k8xK/D3YR8Q' +
            'lwBWNz4vUU29E37/HIZ1Zbnp5ZghIjr6+7pKmnRHl3rzub4PNdY9yuPXZdwIt7HtA36k2F5XgQKBgCa0BZpM84XRs7WHWiS4GHmflVA7HbV+774BxEH5OHLF' +
            '0tuIMeu/DGgBAIitAuY1zX5LO8L66nsTUt/CtTFaqBeRwD9iLMJW9wby+6+KInbYEKgAU8BXSY2u5GmCSP9VAkQHgF0Mo4/YsQENS0mn2FT26YYXzka57C6E' +
            'Kf8HxdEhAoGBAPJ2GFTEJq9Bq4d+61SqG6mjpslrR4hsJpc5vUVKdjYe4Jde3AKM5+Ojw9hXJCnK0I3zThsbm++3JmL1UNGtCK2O0dxB03t+PEfzk3EZPcas' +
            'te95e+XyPEj3WOb5hJDEMX7iMdE+uOPRMtCRD6H+e0bfnnYnKFuiqxVvRN0uEyRz',
          SPKI = 'MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA4oiKb1wYkAd5H4z5gErqX8U0sodm4pE0BkEicUmlCYbZONU3wUAUidB6eDTS4sqWfVGKhMDCHtAC' +
            'U/JC2c515MrvAuRPKouQE+RnR+axh0BOibyPjwVHQKVLbtQkZ1iaeIJV9+rZp8/rycB9l+kGBip5YWLgWH2uqE9FIqILmSE2+nUUBPJBfEhAbBjdlvrqQqt1' +
            'J78JkV5tdhdkulcdDOW9ytpn4yXVuhpiCHMnzVnI1f5wjfRnWMdoFHtCAPVR8DL2nZyUnQ3U5pCG+In5/TMCNFU/tIevpZWO4FkwYTfsdS9yU0k27QP00Upg' +
            'BwnLTWcEqtx+7FKuhmJ65bodqQIDAQAB',
          SEALED = 'IN55A7oXrNdm6yZdko9bg8XKwIcCwCwHqUMOy61SdvxJ5T4VRAfn4BU8fNthnqLqnGIzdnVQKLcxP7ZtNqKm38Binrcaa1epFmr9aH3+ARuY8C12kgCCGuVf' +
            '1U+3GFeCO8TPJotj9V/MAhiQ/qeP0byrhxkcpTxpgMCbKbMpipDtFJxQumO0VhLwEoKVMDRXnWzl4KxBL0oLGOi92Yct6+ozHKP7JhLFDGZk6FT9++ZrWh+w' +
            '8UskUsdLB4+gKzxm7anYDc0BTYh2vHyD0JEVHc29rX9uFiMBW6evdyXo4i6tU6M63++yU+JQxvJoxrPkiTNL50yY7vsMK93ReAX5ZA==',
          PSS = 'k8NQrsw52wKUDmWG8mtt/t/JcGay0zUdDql5kbLmoKOnYwRmiBpqtGk1FgEZ9Ia0+8/3+hswbIpubDOGWftz5L/gq3Vc+bweBHiQseIbDpLCsxySc/fJNUea' +
            'AFU8UAvAwxL1qEcdsNZjjFsGJXDVRJjspMzrbekgQdknwYSRTGzib694ad3f4oMRM86X1uKZyBIkERzVM85RaVVSzi+vDbRgmcCTCCIDZiro4QiHvO7BSPyu' +
            'gSSdElgmfZtrsFGCAZJZ7tU+h2bIaYnoIPIGCicP8aT/93LPTj5kdHD5DGd/Z0ypovIq1i9Ey9EWbmQIZVbbapsGdVZuU4dOLCeDyA==';
        const hex = (b) => [...new Uint8Array(b)].map(x => x.toString(16).padStart(2, '0')).join('');
        const from = (t) => Uint8Array.from(atob(t), (c) => c.charCodeAt(0));
        const te = new TextEncoder(), td = new TextDecoder(), s = crypto.subtle;
        (async () => {
          const out = [], text = te.encode('signed'), oaep = { name: 'RSA-OAEP', hash: 'SHA-256' }, rs = { name: 'RSASSA-PKCS1-v1_5', hash: 'SHA-256' }, pss = { name: 'RSA-PSS', hash: 'SHA-256' };
          const open = await s.importKey('spki', from(SPKI), oaep, true, ['encrypt', 'wrapKey']), own = await s.importKey('pkcs8', from(P8), oaep, true, ['decrypt', 'unwrapKey']);
          out.push(open.type + ' ' + own.type + ' ' + open.algorithm.modulusLength + ' ' + hex(open.algorithm.publicExponent) + ' ' + open.algorithm.hash.name + ' ' + open.usages.join());
          out.push(td.decode(await s.decrypt({ name: 'RSA-OAEP', label: te.encode('L') }, own, from(SEALED))));
          const c = await s.encrypt('RSA-OAEP', open, te.encode('password'));
          out.push(c.byteLength + ' ' + td.decode(await s.decrypt('RSA-OAEP', own, c)));
          const sign = await s.importKey('pkcs8', from(P8), rs, false, ['sign']), check = await s.importKey('spki', from(SPKI), rs, true, ['verify']);
          const sig = await s.sign('RSASSA-PKCS1-v1_5', sign, text);
          out.push(hex(await crypto.subtle.digest('SHA-256', sig)), await s.verify('RSASSA-PKCS1-v1_5', check, sig, text), await s.verify('RSASSA-PKCS1-v1_5', check, sig, te.encode('x')));
          const pv = await s.importKey('spki', from(SPKI), pss, true, ['verify']), ps = await s.importKey('pkcs8', from(P8), pss, true, ['sign']);
          out.push(await s.verify({ name: 'RSA-PSS', saltLength: 32 }, pv, from(PSS), text), await s.verify({ name: 'RSA-PSS', saltLength: 20 }, pv, from(PSS), text));
          out.push(await s.verify({ name: 'RSA-PSS', saltLength: 0 }, pv, await s.sign({ name: 'RSA-PSS', saltLength: 0 }, ps, text), text));
          const jwk = await s.exportKey('jwk', own), pub = await s.exportKey('jwk', open);
          out.push(Object.keys(jwk).sort().join() + ' ' + jwk.alg + ' ' + jwk.e + ' ' + hex(await s.digest('SHA-256', te.encode(['n', 'd', 'p', 'q', 'dp', 'dq', 'qi'].map((m) => jwk[m]).join()))));
          const again = await s.importKey('jwk', jwk, oaep, true, ['decrypt']);
          out.push(hex(await s.exportKey('pkcs8', again)) === hex(from(P8)), hex(await s.exportKey('spki', await s.importKey('jwk', pub, oaep, true, []))) === hex(from(SPKI)));
          const pair = await s.generateKey({ ...rs, modulusLength: 1024, publicExponent: new Uint8Array([1, 0, 1]) }, false, ['sign', 'verify']);
          out.push(pair.publicKey.usages + ' ' + pair.privateKey.usages + ' ' + pair.privateKey.extractable + ' ' + pair.privateKey.algorithm.modulusLength + ' ' + await s.verify(rs, pair.publicKey, await s.sign(rs, pair.privateKey, text), text));
          const aes = await s.generateKey({ name: 'AES-GCM', length: 256 }, true, ['encrypt', 'wrapKey', 'unwrapKey']);
          const raw = hex(await s.exportKey('raw', aes)), wrapped = await s.wrapKey('raw', aes, open, 'RSA-OAEP');
          out.push(hex(await s.exportKey('raw', await s.unwrapKey('raw', wrapped, own, 'RSA-OAEP', 'AES-GCM', true, ['encrypt']))) === raw);
          const gcm = { name: 'AES-GCM', iv: new Uint8Array(12) }, w2 = await s.wrapKey('jwk', own, aes, gcm);
          out.push((await s.exportKey('jwk', await s.unwrapKey('jwk', w2, aes, gcm, oaep, true, ['decrypt']))).d === jwk.d);
          const tries = [
            () => s.importKey('spki', new Uint8Array(30), oaep, true, ['encrypt']),
            () => s.importKey('spki', from(SPKI), oaep, true, ['decrypt']),
            () => s.importKey('pkcs8', from(P8), oaep, true, []),
            () => s.importKey('raw', new Uint8Array(30), oaep, true, ['encrypt']),
            () => s.importKey('jwk', { ...pub, alg: 'RS256' }, oaep, true, ['encrypt']),
            () => s.importKey('jwk', { kty: 'RSA', e: 'AQAB' }, oaep, true, ['encrypt']),
            () => s.encrypt('RSA-OAEP', open, new Uint8Array(191)),
            () => s.decrypt('RSA-OAEP', own, from(SEALED)),
            () => s.encrypt('RSA-OAEP', own, text),
            () => s.sign('RSA-PSS', ps, text),
            () => s.exportKey('spki', own),
            () => s.exportKey('pkcs8', sign),
            () => s.sign('RSASSA-PKCS1-v1_5', ps, text),
            () => s.wrapKey('raw', aes, check, 'RSA-OAEP'),
          ];
          for (const t of tries) { try { await t(); out.push('ok'); } catch (e) { out.push(e.name); } }
          console.log('got ' + out.join('; '));
        })().catch((e) => console.log('got ' + e + (e.stack || '')));
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 5000 * kSlower && console.find("got") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        script.tick();
    }
    EXPECT_EQ(console,
              "got public private 2048 010001 SHA-256 encrypt,wrapKey; "
              "from chrome; "
              "256 password; "
              "7beb1d15563c1c4daa11621ddf2447f5b38ed1798bdd5f69bc37de8dbf3c2b96; "
              "true; "
              "false; "
              "true; "
              "false; "
              "true; "
              "alg,d,dp,dq,e,ext,key_ops,kty,n,p,q,qi RSA-OAEP-256 AQAB 1e86c5eea28b81f2181d73f556b297183f57554cbe96de9f667d26eabde355b5; "
              "true; "
              "true; "
              "verify sign false 1024 true; "
              "true; "
              "true; "
              "DataError; "
              "SyntaxError; "
              "SyntaxError; "
              "NotSupportedError; "
              "DataError; "
              "DataError; "
              "OperationError; "
              "OperationError; "
              "InvalidAccessError; "
              "TypeError; "
              "InvalidAccessError; "
              "InvalidAccessError; "
              "InvalidAccessError; "
              "InvalidAccessError\n");
}

// navigator.mediaSession: handlers kept, the checks pages hit (chzzk.naver.com's live player
// stopped at setActionHandler without it).
TEST(Script, MediaSession) {
    auto doc = parseHtml(R"(<body><script>
        const s = navigator.mediaSession, out = [];
        out.push(s instanceof MediaSession, s.playbackState, s.metadata);
        s.setActionHandler('seekto', () => {});
        s.setActionHandler('play', null);
        try { s.setActionHandler('dance', () => {}); } catch (e) { out.push(e.name); }
        s.metadata = new MediaMetadata({ title: 'Live', artist: 'chzzk', artwork: [{ src: '/a.png', sizes: '96x96' }] });
        out.push(s.metadata.title + '/' + s.metadata.artist + '/' + s.metadata.artwork[0].src);
        s.playbackState = 'playing'; s.playbackState = 'dancing';
        out.push(s.playbackState);
        s.setPositionState({ duration: 10, position: 5 });
        try { s.setPositionState({ duration: 10, position: 11 }); } catch (e) { out.push(e.name); }
        try { s.metadata = {}; } catch (e) { out.push(e.name); }
        console.log(out.join(' '));
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    EXPECT_EQ(console, "true none  TypeError Live/chzzk/https://example.org/a.png playing TypeError TypeError\n");
}

// Text tracks: a player's metadata cues (JW Player's hls.js provider makes them with
// new (VTTCue || TextTrackCue)), kept in order, found by id; the list says what's added.
TEST(Script, TextTracks) {
    auto doc = parseHtml(R"(<body><video id=v></video><script>
        const v = document.getElementById('v'), out = [];
        v.textTracks.onaddtrack = (e) => out.push('addtrack ' + e.track.kind);
        const t = v.addTextTrack('metadata', 'id3');
        out.push(v.textTracks.length + ' ' + (v.textTracks[0] === t) + ' ' + t.kind + ' ' + t.label + ' ' + t.mode);
        const Cue = window.VTTCue || window.TextTrackCue;
        const a = new Cue(5, 6, 'b'), b = new Cue(1, 2, 'a');
        b.id = 'first';
        t.addCue(a); t.addCue(b);
        out.push(t.cues.length + ' ' + t.cues[0].text + t.cues[1].text + ' ' + (t.cues.getCueById('first') === b) + ' ' + (a.track === t));
        t.removeCue(a);
        out.push(t.cues.length + ' ' + a.track);
        try { t.removeCue(a); } catch (e) { out.push(e.name); }
        t.mode = 'disabled';
        out.push(String(t.cues));
        try { new TextTrackCue(0, 1); } catch (e) { out.push(e.name); }
        try { v.addTextTrack('nonsense'); } catch (e) { out.push(e.name); }
        out.push(v.textTracks instanceof TextTrackList);
        setTimeout(() => console.log('got ' + out.join('; ')), 0);
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 400 && console.find("got") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        script.tick();
    }
    EXPECT_EQ(console, "got 1 true metadata id3 hidden; 2 ab true true; 1 null; NotFoundError; null; TypeError; TypeError; true; addtrack metadata\n");
}

// Web Workers: a script on a thread of its own. Messages there and back (a transferred
// buffer left detached; a Map that holds itself); the worker's scope is no window; what
// it throws is the Worker's "error"; terminate() ends one that never stops.
TEST(Script, Workers) {
    auto doc = parseHtml(R"(<body><div id="probe"></div><script>
        const out = [];
        const src = `
          const seen = [typeof window, typeof document, typeof importScripts, self instanceof WorkerGlobalScope, typeof postMessage, name,
                        typeof probe, typeof Window, typeof self.addEventListener];
          // A worker has no document: its requests are made all the same.
          const x = new XMLHttpRequest(); x.open('GET', 'https://example.org/data.json');
          seen.push(new Request('https://example.org/r?a=1').url, Response.redirect('https://example.org/b').headers.get('location'));
          onmessage = (e) => {
            if (typeof e.data !== 'object') return;
            const { bytes, map } = e.data;
            let sum = 0;
            for (const b of bytes) sum += b;
            const back = new Float64Array([sum, bytes.length]);
            postMessage({ seen, back, self: map.get('me') === map, size: map.size, when: e.data.when instanceof Date }, [back.buffer]);
          };
          addEventListener('message', (e) => { if (e.data === 'throw') throw new RangeError('on purpose'); });
        `;
        const w = new Worker(URL.createObjectURL(new Blob([src], { type: 'text/javascript' })), { name: 'calc' });
        const bytes = new Uint8Array([1, 2, 3, 250]);
        const map = new Map(); map.set('me', map);
        w.onmessage = (e) => {
          const d = e.data;
          out.push(d.seen.join(','), d.back[0] + '/' + d.back[1], d.back instanceof Float64Array, d.self, d.size, d.when);
          w.postMessage('throw');
        };
        w.onerror = (e) => { out.push('error ' + /on purpose/.test(e.message)); };
        w.postMessage({ bytes, map, when: new Date(0) }, [bytes.buffer]);
        out.push('sent ' + bytes.byteLength);
        const loop = new Worker(URL.createObjectURL(new Blob(['for (;;) {}'])));
        setTimeout(() => loop.terminate(), 50);
        const check = () => { if (out.length >= 8) console.log('got ' + out.join('; ')); else setTimeout(check, 10); };
        check();
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view level, const std::string& text) {
        if (text.find("on purpose") == std::string::npos) console += std::string(level) + ":" + text + "\n";
    };
    auto script = std::make_unique<PageScript>(*doc, host);
    script->run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 4000 * kSlower && console.find("got") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        script->tick();
    }
    EXPECT_EQ(console, "log:got sent 0; undefined,undefined,function,true,function,calc,undefined,undefined,function,https://example.org/r?a=1,https://example.org/b; 256/4; true; true; 1; true; error true\n");
    script.reset();   // (the looping worker ended with terminate(); the other ends here)
}

// MessagePorts to and from a worker: one sent to it (what had been posted to the port goes
// with it), one it sends back; to a worker whose script is still on its way too. A port not
// in the transfer list can't be sent.
TEST(Script, WorkersTakePorts) {
    auto doc = parseHtml(R"(<body><script>
        const out = [];
        const add = (s) => { out.push(s); if (out.length === 7) console.log('got ' + out.sort().join('; ')); };
        const src = `onmessage = (e) => {
            const port = e.data.port;
            const same = port === e.ports[0] && port instanceof MessagePort;
            port.onmessage = (m) => port.postMessage(e.data.tag + ' heard ' + m.data + ' ' + same);
            const c = new MessageChannel();
            c.port1.onmessage = (m) => c.port1.postMessage(e.data.tag + ' back ' + m.data);
            postMessage({ mine: c.port2 }, [c.port2]);
          };`;
        for (const [tag, url] of [['made', URL.createObjectURL(new Blob([src]))], ['fetched', '/worker.js']]) {
          const w = new Worker(url), c = new MessageChannel();
          c.port2.postMessage('early');
          c.port2.onmessage = (e) => add(e.data);
          w.postMessage({ tag, port: c.port1 }, { transfer: [c.port1] });
          c.port2.postMessage('late');
          w.onmessage = (e) => { const p = e.ports[0]; p.onmessage = (m) => add(m.data); e.data.mine.postMessage('hi'); };
          if (tag === 'made') try { w.postMessage({ port: new MessageChannel().port1 }); } catch (e) { add('refused ' + e.name); }
        }
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view level, const std::string& text) { console += std::string(level) + ":" + text + "\n"; };
    std::function<void()> answer;   // (the fetched one's script, a while on)
    host.fetch = [&](const PageScript::Host::Request&, std::function<void(PageScript::Host::Response)> done) {
        answer = [done] {
            PageScript::Host::Response r;
            r.ok = true;
            r.status = 200;
            r.url = "https://example.org/worker.js";
            r.body = "onmessage = (e) => { const port = e.data.port; const same = port === e.ports[0] && port instanceof MessagePort;"
                     " port.onmessage = (m) => port.postMessage(e.data.tag + ' heard ' + m.data + ' ' + same);"
                     " const c = new MessageChannel(); c.port1.onmessage = (m) => c.port1.postMessage(e.data.tag + ' back ' + m.data);"
                     " postMessage({ mine: c.port2 }, [c.port2]); };";
            done(r);
        };
    };
    auto script = std::make_unique<PageScript>(*doc, host);
    script->run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 4000 * kSlower && console.find("got") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (i == 60 && answer) answer();
        script->tick();
    }
    EXPECT_EQ(console, "log:got fetched back hi; fetched heard early true; fetched heard late true; made back hi; made heard early true; made heard late true; refused DataCloneError\n");
}

// fetch(): where the browser gives an answer's body as it arrives (Host::fetch_pieces), the
// page has the response once its head is in and reads each part as it comes, not when all
// of it has; text() still waits for the whole; one that stops short fails the read; and
// one the page may not see (CORS) is refused at its head, whatever comes after.
TEST(Script, FetchBodiesComeAsTheyArrive) {
    auto doc = parseHtml(R"(<body><script>
        const text = (b) => new TextDecoder().decode(b);
        fetch('/video', { method: 'POST', body: 'a' }).then(async (r) => {
            console.log('head ' + r.status + ' ' + r.headers.get('x-kind') + ' ' + r.bodyUsed);
            const reader = r.body.getReader();
            for (;;) { const { value, done } = await reader.read(); if (done) break; console.log('part ' + text(value)); }
            console.log('end');
        });
        fetch('/whole', { method: 'POST', body: 'b' }).then(r => r.text()).then(t => console.log('text ' + t));
        fetch('/short', { method: 'POST', body: 'c' }).then(async (r) => {
            const reader = r.body.getReader();
            console.log('short ' + text((await reader.read()).value));
            try { await reader.read(); console.log('short went on'); } catch (e) { console.log('short ' + e.name); }
        });
        fetch('https://other.example/secret', { method: 'POST', body: 'd' }).then(() => console.log('seen'), e => console.log('refused ' + e.name));
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    std::map<std::string, std::function<void(PageScript::Host::Response)>> heads;
    std::map<std::string, std::function<bool(std::string, bool, std::string)>> pieces;
    host.fetch = [&](const PageScript::Host::Request&, std::function<void(PageScript::Host::Response)>) { console += "asked for whole\n"; };
    host.fetch_pieces = [&](const PageScript::Host::Request& r, std::function<void(PageScript::Host::Response)> head,
                            std::function<bool(std::string, bool, std::string)> piece) {
        heads[r.url] = std::move(head);
        pieces[r.url] = std::move(piece);
    };
    auto script = std::make_unique<PageScript>(*doc, host);
    script->run([](const std::string&) { return std::nullopt; });
    const auto turn = [&] { for (int i = 0; i < 5; ++i) script->tick(); };
    const auto head = [&](const std::string& url) {
        PageScript::Host::Response r;
        r.ok = true;
        r.status = 200;
        r.url = url;
        r.headers = {{"x-kind", "stream"}};
        heads.at(url)(r);
        turn();
    };
    turn();
    ASSERT_EQ(heads.size(), 4u);
    const std::string at = "https://example.org";
    head(at + "/video");
    EXPECT_EQ(console, "head 200 stream false\n");   // before any of its body
    pieces.at(at + "/video")("one", false, {});
    turn();
    EXPECT_EQ(console, "head 200 stream false\npart one\n");   // read while the rest is still to come
    pieces.at(at + "/video")("two", false, {});
    pieces.at(at + "/video")({}, true, {});
    turn();
    EXPECT_EQ(console, "head 200 stream false\npart one\npart two\nend\n");
    console.clear();
    head(at + "/whole");
    pieces.at(at + "/whole")("all ", false, {});
    turn();
    EXPECT_EQ(console, "");   // text() waits for the end
    pieces.at(at + "/whole")("of it", true, {});
    turn();
    EXPECT_EQ(console, "text all of it\n");
    console.clear();
    head(at + "/short");
    pieces.at(at + "/short")("some", false, {});
    pieces.at(at + "/short")({}, true, "the connection was lost");
    turn();
    EXPECT_EQ(console, "short some\nshort TypeError\n");
    console.clear();
    head("https://other.example/secret");   // no Access-Control-Allow-Origin
    pieces.at("https://other.example/secret")("secret", true, {});
    turn();
    EXPECT_EQ(console.substr(console.find('\n') + 1), "refused TypeError\n") << console;   // (after the notice of why)
}

// Who hears of a wheel's turn, asked without telling anybody: only what it's over and what
// that's in, and whether it might keep the page from scrolling.
TEST(Script, WhoHearsTheWheel) {
    Page page("<div id=plain><p id=in>a</p></div><div id=map><p id=town>b</p></div><div id=told>c</div><div id=attr onwheel='1'>d</div><div id=handler>e</div>"
              "<script>const $ = id => document.getElementById(id); let n = 0;"
              "$('map').addEventListener('wheel', () => ++n); $('told').addEventListener('wheel', () => ++n, {passive: true});"
              "$('handler').onwheel = () => ++n; $('plain').addEventListener('click', () => ++n);</script>");
    using Heard = PageScript::WheelHeard;
    const auto heard = [&](const char* id) { return page.script->wheelHeard(page.byId(id)); };
    EXPECT_EQ(heard("in"), Heard::Nobody);
    EXPECT_EQ(heard("town"), Heard::MayKeep);
    EXPECT_EQ(heard("told"), Heard::Told);
    EXPECT_EQ(heard("attr"), Heard::MayKeep);
    EXPECT_EQ(heard("handler"), Heard::MayKeep);
    // In a frame of the page's own, its window hears too, and not the page's.
    Page outer("<body><iframe id=f></iframe><script>const w = document.getElementById('f').contentWindow; w.document.body.innerHTML = '<p>in it</p>';"
               "if (location.hash !== '#no') w.addEventListener('wheel', () => 1, {passive: false});</script>");
    const Node* in = outer.script->frameDocument(outer.byId("f"));
    ASSERT_NE(in, nullptr);
    EXPECT_EQ(outer.script->wheelHeard(in), Heard::MayKeep);
    EXPECT_EQ(outer.script->wheelHeard(outer.byId("f")), Heard::Nobody);
}

// A page that aborts a fetch, before its answer or in the middle of it, or cancels its stream:
// the next piece is told that no more is wanted, so the browser stops the transfer. (Each
// preview youtube.com gave up went on to its end, and what was wanted waited for it.)
TEST(Script, AbandonedFetchesWantNoMore) {
    auto doc = parseHtml(R"(<body><script>
        const stop = {};
        const ask = (name) => { stop[name] = new AbortController(); return fetch('/' + name, { method: 'POST', body: 'x', signal: stop[name].signal }); };
        ask('kept').then(async r => { const t = await r.text(); console.log('kept ' + t); });
        ask('early').catch(e => console.log('early ' + e.name));
        ask('midway').then(async r => { const c = r.body.getReader(); await c.read(); try { await c.read(); } catch (e) { console.log('midway ' + e.name); } });
        ask('cancelled').then(async r => { const c = r.body.getReader(); await c.read(); await c.cancel(); console.log('cancelled'); });
        addEventListener('resize', () => { (innerWidth === 500 ? stop.early : stop.midway).abort(); });
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    std::map<std::string, std::function<void(PageScript::Host::Response)>> heads;
    std::map<std::string, std::function<bool(std::string, bool, std::string)>> pieces;
    host.fetch = [&](const PageScript::Host::Request&, std::function<void(PageScript::Host::Response)>) {};
    host.fetch_pieces = [&](const PageScript::Host::Request& r, std::function<void(PageScript::Host::Response)> head,
                            std::function<bool(std::string, bool, std::string)> piece) {
        const std::string name = r.url.substr(r.url.rfind('/') + 1);
        heads[name] = std::move(head);
        pieces[name] = std::move(piece);
    };
    auto script = std::make_unique<PageScript>(*doc, host);
    script->run([](const std::string&) { return std::nullopt; });
    const auto turn = [&] { for (int i = 0; i < 5; ++i) script->tick(); };
    const auto head = [&](const std::string& name) {
        PageScript::Host::Response r;
        r.ok = true;
        r.status = 200;
        r.url = "https://example.org/" + name;
        heads.at(name)(r);
        turn();
    };
    turn();
    ASSERT_EQ(heads.size(), 4u);
    script->resized(500, 500);
    turn();
    for (const char* name : {"kept", "early", "midway", "cancelled"}) head(name);
    EXPECT_TRUE(pieces.at("kept")("a", false, {}));
    EXPECT_FALSE(pieces.at("early")("a", false, {}));
    EXPECT_TRUE(pieces.at("midway")("a", false, {}));
    EXPECT_TRUE(pieces.at("cancelled")("a", false, {}));
    turn();
    script->resized(600, 500);
    turn();
    EXPECT_TRUE(pieces.at("kept")("b", false, {}));
    EXPECT_FALSE(pieces.at("midway")("b", false, {}));
    EXPECT_FALSE(pieces.at("cancelled")("b", false, {}));
    EXPECT_FALSE(pieces.at("midway")("c", true, {}));   // (nor after)
    (void)pieces.at("kept")("c", true, {});
    turn();
    EXPECT_EQ(console, "early AbortError\ncancelled\nmidway AbortError\nkept abc\n");
}

// new Worker(url, {type: 'module'}): its imports by the page's way, a blob the page made too;
// what's sent to it meanwhile waits. One that can't load is the Worker's error; import() in
// a classic one works as well.
TEST(Script, WorkersCanBeModules) {
    auto doc = parseHtml(R"(<body><script>
        const out = [];
        const add = (s) => { out.push(s); if (out.length === 4) console.log(out.sort().join('; ')); };
        const blob = (s) => URL.createObjectURL(new Blob([s], { type: 'text/javascript' }));
        const inner = blob('export const word = "inner";');
        const w = new Worker(blob(`import { twice } from 'https://example.org/lib/twice.js'; import { word } from '${inner}';
            const more = await import('https://example.org/lib/more.js');
            onmessage = (e) => postMessage([twice(e.data), word, more.default, typeof this, typeof importScripts].join());`), { type: 'module' });
        w.postMessage(21);
        w.onmessage = (e) => add('module ' + e.data);
        const bad = new Worker(blob(`import 'https://example.org/lib/gone.js';`), { type: 'module' });
        bad.onerror = () => add('failed');
        const old = new Worker(blob(`onmessage = async (e) => postMessage((await import('https://example.org/lib/twice.js')).twice(e.data));`));
        old.postMessage(4);
        old.onmessage = (e) => add('classic ' + e.data);
        try { new Worker(inner, { type: 'other' }); } catch (e) { add(e.name); }
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view level, const std::string& text) { console += std::string(level) + ":" + text + "\n"; };
    std::vector<std::function<void()>> later;
    host.fetch_script = [&](const std::string& url, const std::string&, bool module, std::function<void(std::optional<std::string>)> done) {
        later.push_back([=] {
            EXPECT_TRUE(module);
            if (url.ends_with("/twice.js")) done("import { two } from './two.js'; export const twice = (n) => n * two;");
            else if (url.ends_with("/two.js")) done("export const two = 2;");
            else if (url.ends_with("/more.js")) done("export default 'more';");
            else done(std::nullopt);
        });
    };
    auto script = std::make_unique<PageScript>(*doc, host);
    script->run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 4000 * kSlower && console.find("log:") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        for (auto& f : std::exchange(later, {})) f();
        script->tick();
    }
    EXPECT_TRUE(console.ends_with("log:TypeError; classic 8; failed; module 42,inner,more,undefined,function\n")) << console;
}

// OffscreenCanvas: drawn on by itself, taken from a page's canvas (what's drawn is on the
// page), and sent to a worker, whose frames come back; pictures go both ways.
TEST(Script, OffscreenCanvasesDrawHereAndInWorkers) {
    auto doc = parseHtml(R"(<body><canvas id=a width=4 height=2></canvas><canvas id=b width=3 height=3></canvas><canvas id=c width=2 height=2></canvas><script>
        const say = (...x) => console.log(...x), px = (c, x, y) => c.getContext('2d').getImageData(x, y, 1, 1).data.join();
        const tried = (f) => { try { f(); return 'ok'; } catch (e) { return e.name; } };
        const o = new OffscreenCanvas(5, 4), x = o.getContext('2d');
        x.fillStyle = 'red'; x.fillRect(0, 0, 5, 4);
        say(o instanceof OffscreenCanvas, o instanceof EventTarget, o instanceof HTMLCanvasElement, String(o), o.width, o.height, x.canvas === o,
            x instanceof OffscreenCanvasRenderingContext2D, px(o, 1, 1));
        const bm = o.transferToImageBitmap();
        say(bm.width, bm.height, px(o, 1, 1));
        c.getContext('2d').drawImage(bm, 0, 0); say(px(c, 0, 0));
        const r = document.createElement('canvas'); r.width = 2; r.height = 2;
        r.getContext('bitmaprenderer').transferFromImageBitmap(bm);
        say(bm.width, r.getContext('2d'), r.toDataURL().length > 40);
        // The page's canvas by its OffscreenCanvas: the same pixels.
        const t = a.transferControlToOffscreen();
        t.getContext('2d').fillStyle = 'blue'; t.getContext('2d').fillRect(0, 0, 4, 2);
        c.getContext('2d').drawImage(a, 0, 0); say(px(c, 1, 1), t.width, tried(() => a.getContext('2d')), tried(() => a.transferControlToOffscreen()), tried(() => { a.width = 9; }));
        say(tried(() => c.transferControlToOffscreen()), tried(() => postMessage(o, '*')), tried(() => structuredClone(new OffscreenCanvas(1, 1))));
        o.convertToBlob().then(async (blob) => { const b = new Uint8Array(await blob.arrayBuffer()); say(blob.type, String.fromCharCode(...b.slice(1, 4)), b[19], b[23]); });
        // In a worker.
        const src = `onmessage = async (e) => {
            const { canvas, picture, data } = e.data;
            const c = canvas.getContext('2d');
            const own = new OffscreenCanvas(1, 1); own.getContext('2d').drawImage(picture, 0, 0);
            postMessage([canvas instanceof OffscreenCanvas, canvas.width, e.ports.length, own.getContext('2d').getImageData(0, 0, 1, 1).data.join(), data.data.join(), typeof document, typeof requestAnimationFrame]);
            let n = 0;
            const frame = (now) => { canvas.width = 6; c.fillStyle = n % 2 ? 'lime' : 'yellow'; c.fillRect(0, 0, 6, 3); if (++n < 4) requestAnimationFrame(frame);
                                     else postMessage(own.transferToImageBitmap()); };
            requestAnimationFrame(frame);
          };`;
        const w = new Worker(URL.createObjectURL(new Blob([src])));
        const canvas = b.transferControlToOffscreen();
        const g = new OffscreenCanvas(1, 1).getContext('2d'); g.fillStyle = '#010203'; g.fillRect(0, 0, 1, 1);
        const picture = g.canvas.transferToImageBitmap();
        w.postMessage({ canvas, picture, data: new ImageData(new Uint8ClampedArray([9, 8, 7, 255]), 1, 1) }, [canvas, picture]);
        say(picture.width, canvas.width, tried(() => canvas.getContext('2d')));
        w.onmessage = (e) => {
          if (Array.isArray(e.data)) return say('worker', e.data.join(' '));
          say('back', e.data instanceof ImageBitmap);
          const look = () => { c.getContext('2d').drawImage(b, 0, 0); const at = px(c, 1, 1); if (at === '0,255,0,255') say('shown', b.width, b.height); else setTimeout(look, 5); };
          look();
        };
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view level, const std::string& text) { console += std::string(level) + ":" + text + "\n"; };
    auto script = std::make_unique<PageScript>(*doc, host);
    script->run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 4000 * kSlower && console.find("shown") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        script->tick();
    }
    EXPECT_EQ(console, "log:true true false [object OffscreenCanvas] 5 4 true true 255,0,0,255\nlog:5 4 0,0,0,0\nlog:255,0,0,255\nlog:0 null true\n"
                       "log:0,0,255,255 4 InvalidStateError InvalidStateError InvalidStateError\nlog:InvalidStateError DataCloneError DataCloneError\n"
                       "log:0 0 InvalidStateError\nlog:image/png PNG 5 4\n"
                       "log:worker true 3 0 1,2,3,255 9,8,7,255 undefined function\nlog:back true\nlog:shown 6 3\n");
}

// A page and a frame in it, each its own engine: postMessage both ways (the browser's
// part, which checks the target origin, played here). The frame's parent is its page's
// window, not its own; a message's source is the window it came from.
// A frame's script: the page it was loaded from, the origins it's in, and its size changed.
TEST(Script, FrameReferrerAncestorsAndResize) {
    auto doc = parseHtml(R"(<body><script>
        const seen = [document.referrer, location.ancestorOrigins.length, location.ancestorOrigins[0], location.ancestorOrigins.item(0),
                      location.ancestorOrigins.item(1), location.ancestorOrigins.contains('https://page.example'), innerWidth];
        addEventListener('resize', () => { console.log(seen.join(',') + ' -> ' + innerWidth + 'x' + innerHeight); });
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://frame.example/embed";
    host.base = host.url;
    host.framed = true;
    host.viewport_w = 300;
    host.viewport_h = 150;
    host.referrer = "https://page.example/";
    host.ancestor_origins = {"https://page.example"};
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    script.resized(300, 150);   // (the same: nothing)
    script.resized(700, 394);
    EXPECT_EQ(console, "https://page.example/,1,https://page.example,https://page.example,,true,300 -> 700x394\n");
}

// matchMedia: what it says follows the window's size, and those listening hear of it
// once for each change (after "resize"), but not those that stopped, nor of sizes that
// change nothing for them.
TEST(Script, MatchMediaFollowsTheSize) {
    auto doc = parseHtml(R"(<body><script>
        const log = (...a) => console.log(a.join(' '));
        const wide = matchMedia('(min-width: 500px)'), other = matchMedia('(min-width: 500px)'), tall = matchMedia('(min-height: 1000px)');
        log(wide.matches, wide.media, wide instanceof MediaQueryList, wide instanceof EventTarget);
        addEventListener('resize', () => log('resize', innerWidth, wide.matches));
        wide.addEventListener('change', e => log('change', e.type, e.matches, e.media, e.target === wide));
        const old = e => log('old', e.matches), gone = () => log('gone');
        other.addListener(old);
        other.addListener(gone);
        other.removeListener(gone);
        other.onchange = e => log('on', e.matches);
        tall.onchange = () => log('tall');
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = host.base = "https://a.example/";
    host.viewport_w = 300;
    host.viewport_h = 150;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    script.resized(400, 150);   // (nothing matches otherwise)
    script.resized(700, 150);
    script.resized(800, 150);
    script.resized(300, 150);
    EXPECT_EQ(console,
              "false (min-width: 500px) true true\n"
              "resize 400 false\n"
              "resize 700 true\nchange change true (min-width: 500px) true\nold true\non true\n"
              "resize 800 true\n"
              "resize 300 false\nchange change false (min-width: 500px) true\nold false\non false\n");
}

// A frame in a frame: parent and top are other windows; postMessage to each goes its way.
TEST(Script, NestedFrameTop) {
    auto doc = parseHtml(R"(<body><script>
        console.log([parent === top, top.top === top, parent.top === top, parent.parent === top].join(','));
        parent.postMessage('p', '*');
        top.postMessage('t', '*');
        </script>)");
    std::string got;
    PageScript::Host host;
    host.url = "https://inner.example/";
    host.base = host.url;
    host.framed = true;
    host.ancestor_origins = {"https://mid.example", "https://top.example"};
    host.console = [&got](std::string_view, const std::string& text) { got += text + ";"; };
    host.post_to_parent = [&got](std::shared_ptr<const CrossMessage>, const std::string& target) { got += "parent " + target + ";"; };
    host.post_to_top = [&got](std::shared_ptr<const CrossMessage>, const std::string& target) { got += "top " + target + ";"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    EXPECT_EQ(got, "false,true,true,true;parent *;top *;");
}

TEST(Script, FrameMessages) {
    auto outer_doc = parseHtml(R"(<body><iframe id=f src="https://frame.example/w.html"></iframe><script>
        const f = document.getElementById('f'), out = [];
        addEventListener('message', (e) => {
          out.push(e.origin + ' ' + (e.source === f.contentWindow) + ' ' + e.data.n + ' ' + e.data.buf.byteLength);
          if (out.length === 1) f.contentWindow.postMessage({ n: e.data.n + 1 }, 'https://frame.example');
          else console.log('page got ' + out.join('; '));
        });
        f.contentWindow.postMessage('wrong origin', 'https://elsewhere.example');
        </script>)");
    auto inner_doc = parseHtml(R"(<body><script>
        const seen = [parent === window, top === parent, window.frameElement];
        try { parent.location.href; } catch (e) { seen.push(e.name); }
        addEventListener('message', (e) => {
          console.log('frame got ' + e.origin + ' ' + (e.source === parent) + ' ' + JSON.stringify(e.data) + ' ' + seen.join(','));
          parent.postMessage({ n: e.data.n + 1, buf: new ArrayBuffer(3) }, '*');
        });
        parent.postMessage({ n: 1, buf: new ArrayBuffer(2) }, '*');
        </script>)");
    const auto frameNode = [&]() -> const Node* {
        std::vector<Node*> todo{outer_doc->root()};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (n->isHtml("iframe")) return n;
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
        return nullptr;
    };
    std::string console;
    std::unique_ptr<PageScript> outer, inner;
    std::vector<std::function<void()>> posted;   // (the browser's loop, as it were)
    const Node* iframe = nullptr;
    PageScript::Host oh;
    oh.url = "https://example.org/page.html";
    oh.base = oh.url;
    oh.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    oh.post_to_frame = [&](const Node* f, std::shared_ptr<const CrossMessage> m, const std::string& target) {
        if (target != "*" && target != "https://frame.example") return;   // (not that frame's origin)
        posted.push_back([&, m] { inner->receiveMessage(m, "https://example.org", nullptr); });
        iframe = f;
    };
    PageScript::Host ih;
    ih.url = "https://frame.example/w.html";
    ih.base = ih.url;
    ih.framed = true;
    ih.console = oh.console;
    ih.post_to_parent = [&](std::shared_ptr<const CrossMessage> m, const std::string& target) {
        if (target != "*" && target != "https://example.org") return;
        posted.push_back([&, m] { outer->receiveMessage(m, "https://frame.example", frameNode()); });
    };
    outer = std::make_unique<PageScript>(*outer_doc, oh);
    outer->run([](const std::string&) { return std::nullopt; });
    inner = std::make_unique<PageScript>(*inner_doc, ih);
    inner->run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 200 && console.find("page got") == std::string::npos; ++i) {
        std::vector<std::function<void()>> now;
        now.swap(posted);
        for (auto& f : now) f();
        outer->tick();
        inner->tick();
    }
    EXPECT_EQ(console, "frame got https://example.org true {\"n\":2} false,true,,SecurityError\n"
                       "page got https://frame.example true 1 2; https://frame.example true 3 3\n");
    EXPECT_EQ(iframe, frameNode());
}

// A body's onload, onresize and so on are its window's handlers, as attributes or set.
TEST(Script, BodyHandlersAreTheWindows) {
    Page p(R"X(<body onload="console.log('load', this === window, event.type)" onresize="console.log('resize')" onclick="console.log('click')">
<script>
  window.addEventListener('load', () => {
    window.dispatchEvent(new Event('resize'));
    document.body.dispatchEvent(new Event('load'));    // (not the window's)
    document.body.dispatchEvent(new Event('click', { bubbles: true }));
    document.body.onresize = () => console.log('set');
    console.log(document.body.onresize === window.onresize);
    window.dispatchEvent(new Event('resize'));
  });
</script></body>)X");
    EXPECT_EQ(p.console, "log:resize\nlog:click\nlog:true\nlog:set\nlog:load true load\n");
}

// Another site's picture drawn on a canvas: shown, but the canvas isn't to be read, nor
// one it's drawn on in turn, until it's made anew.
TEST(Script, AnothersPictureTaintsACanvas) {
    const auto doc = parseHtml("<canvas id=a width=4 height=4></canvas><canvas id=b width=4 height=4></canvas><script>const own = new Image(); own.src = '/own.png';"
        "const other = new Image(); other.crossOrigin = 'anonymous'; other.src = 'https://other.example/x.png';"
        "const a = document.getElementById('a'), b = document.getElementById('b'), x = a.getContext('2d'), y = b.getContext('2d');"
        "const tries = c => [() => c.getContext('2d').getImageData(0, 0, 1, 1), () => c.toDataURL(), () => c.toBlob(() => 0)]"
        ".map(f => { try { f(); return 'read'; } catch (e) { return e.name; } }).join();"
        "x.drawImage(own, 0, 0); console.log(tries(a));"
        "x.drawImage(other, 0, 0); console.log(tries(a)); y.drawImage(a, 0, 0); console.log(tries(b));"
        "a.width = 4; console.log(tries(a)); x.globalAlpha = 0; x.drawImage(other, 0, 0); console.log(tries(a));"
        "</script>");
    std::string console, asked;
    PageScript::Host host;
    host.url = host.base = "https://example.org/page.html";
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    host.load_image = [&asked](const std::string& url, bool cors) { asked += url + (cors ? " cors\n" : "\n"); };
    host.image_pixels = [](const std::string& url) -> std::shared_ptr<const Raster> {
        auto r = std::make_shared<Raster>();
        r->width = r->height = 2;
        r->rgba.assign(16, 200);
        r->tainted = url.find("other") != std::string::npos;
        return r;
    };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    EXPECT_EQ(console, "read,read,read\nSecurityError,SecurityError,SecurityError\nSecurityError,SecurityError,SecurityError\nread,read,read\nSecurityError,SecurityError,SecurityError\n");
    EXPECT_EQ(asked, "https://example.org/own.png\nhttps://other.example/x.png cors\n");
}

// A clip that's whole pixels of a rectangle is only that rectangle drawn in: the same as
// through a mask, whatever the operator, also when nothing's left of it or it's taken back.
TEST(Script, CanvasClipsToWholePixels) {
    Page p(R"(<body><canvas id=c width=12 height=12></canvas><script>
        const x = document.getElementById('c').getContext('2d');
        const px = (X, Y) => Array.from(x.getImageData(X, Y, 1, 1).data).join('-');
        const rect = (...r) => { x.beginPath(); x.rect(...r); x.clip(); };
        const fill = c => { x.fillStyle = c; x.fillRect(0, 0, 12, 12); };
        const out = [];
        for (const op of ['source-over', 'copy', 'source-in', 'destination-out', 'xor', 'multiply']) {
            x.clearRect(0, 0, 12, 12); fill('#f00');
            x.save(); rect(2, 2, 4, 4); x.globalCompositeOperation = op; fill('#0000ff'); x.restore();
            out.push(op + ' ' + px(3, 3) + ' ' + px(7, 3) + ' ' + px(1, 1));
        }
        x.clearRect(0, 0, 12, 12);
        x.save(); rect(0, 0, 12, 12); rect(4, 4, 8, 8); rect(0, 0, 6, 6); fill('#0f0'); x.restore();   // 4 to 6 is left
        out.push('in each other ' + [3, 4, 5, 6].map(i => px(i, i)).join(' '));
        x.clearRect(0, 0, 12, 12);
        x.save(); rect(0, 0, 3, 3); rect(6, 6, 3, 3); fill('#0f0'); x.restore();
        out.push('nothing ' + px(1, 1) + ' ' + px(7, 7));
        x.save(); rect(2.5, 0, 4, 12); fill('#0f0'); x.restore();
        out.push('half ' + px(2, 5) + ' ' + px(3, 5) + ' ' + px(6, 5));
        fill('#0f0');
        out.push('after ' + px(11, 11));
        console.log(out.join('\n'));
        </script>)");
    EXPECT_EQ(p.console,
              "log:source-over 0-0-255-255 255-0-0-255 255-0-0-255\n"
              "copy 0-0-255-255 255-0-0-255 255-0-0-255\n"
              "source-in 0-0-255-255 255-0-0-255 255-0-0-255\n"
              "destination-out 0-0-0-0 255-0-0-255 255-0-0-255\n"
              "xor 0-0-0-0 255-0-0-255 255-0-0-255\n"
              "multiply 0-0-0-255 255-0-0-255 255-0-0-255\n"
              "in each other 0-0-0-0 0-255-0-255 0-255-0-255 0-0-0-0\n"
              "nothing 0-0-0-0 0-0-0-0\n"
              "half 0-255-0-128 0-255-0-255 0-255-0-128\n"
              "after 0-255-0-255\n") << p.console;
}

// The window's "load" comes once the pictures are here, after their own; readyState says so.
TEST(Script, LoadWaitsForPictures) {
    const auto doc = parseHtml("<img src=a.png onload=\"console.log('a')\"><img src=lazy.png loading=lazy><script>"
        "addEventListener('DOMContentLoaded', () => console.log('dom', document.readyState));"
        "addEventListener('load', () => console.log('load', document.readyState));"
        "const i = new Image(); i.onload = () => console.log('b'); i.src = 'b.png';</script>");
    std::string console;
    std::set<std::string> pending{"https://example.org/a.png", "https://example.org/b.png", "https://example.org/lazy.png"};
    PageScript::Host host;
    host.url = host.base = "https://example.org/page.html";
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    host.load_image = [](const std::string&, bool) {};
    host.image_pending = [&pending](const std::string& url) { return pending.count(url) > 0; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    const auto came = [&](const std::string& url) {
        pending.erase(url);
        script.imageLoaded(url, true);
        script.tick(true);
    };
    script.tick(true);
    EXPECT_TRUE(script.busy());
    EXPECT_EQ(console, "dom interactive\n");
    came("https://example.org/a.png");
    EXPECT_EQ(console, "dom interactive\na\n");
    came("https://example.org/b.png");
    EXPECT_EQ(console, "dom interactive\na\nb\nload complete\n");
    script.tick(true);
    EXPECT_FALSE(script.busy());
    EXPECT_EQ(console, "dom interactive\na\nb\nload complete\n");
}

// An async script comes when it comes: after the page's own, which don't wait for it, though
// "load" does. What it writes goes nowhere; `async` says which scripts are.
TEST(Script, AsyncScriptsAreNotWaitedFor) {
    const auto doc = parseHtml("<script async src=ad.js></script><script>console.log('inline', document.scripts[0].async, document.scripts[1].async);"
        "const s = document.createElement('script'); console.log(s.async, s.defer, s.hasAttribute('async'));"
        "s.async = false; console.log(s.async); s.async = s.defer = true; console.log(s.async, s.defer, s.hasAttribute('async'), s.hasAttribute('defer'));"
        "addEventListener('DOMContentLoaded', () => console.log('dom')); addEventListener('load', () => console.log('load'));"
        "</script><script defer src=own.js></script><script async src=none.js onerror=\"console.log('none')\"></script>");
    std::string console;
    std::map<std::string, std::function<void(std::optional<std::string>)>> asked;
    PageScript::Host host;
    host.url = host.base = "https://example.org/page.html";
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    host.fetch_script = [&asked](const std::string& url, const std::string&, bool, std::function<void(std::optional<std::string>)> done) { asked[url] = std::move(done); };
    PageScript script(*doc, host);
    script.run([](const std::string& url) -> std::optional<std::string> {
        if (url.ends_with("own.js")) return "console.log('own')";
        return std::nullopt;
    });
    script.tick(true);
    const std::string before = "inline true false\ntrue false false\nfalse\ntrue true true true\nown\ndom\n";
    EXPECT_EQ(console, before);
    ASSERT_EQ(asked.size(), 2u);
    asked["https://example.org/ad.js"]("console.log('ad'); document.write('<p id=written>'); console.log(document.getElementById('written'))");
    script.tick(true);
    EXPECT_EQ(console, before + "ad\nnull\n");
    asked["https://example.org/none.js"](std::nullopt);
    script.tick(true);
    EXPECT_EQ(console, before + "ad\nnull\nnone\nload\n");
}

// The page's scripts run in order as they come: one that hasn't come holds up those after
// it, not those before; those that are here run one after another.
TEST(Script, ScriptsRunAsTheyCome) {
    const auto doc = parseHtml("<script src=a.js></script><script>console.log('inline')</script><script src=b.js onerror=\"console.log('no b')\"></script>"
        "<script defer src=d.js></script><script src=c.js></script>");
    std::string console;
    std::map<std::string, std::string> here{{"a", "console.log('a')"}};
    std::set<std::string> coming{"b", "c", "d"};
    std::map<std::string, std::function<void(std::optional<std::string>)>> asked;
    const auto name = [](const std::string& url) { return url.substr(url.size() - 4, 1); };
    PageScript::Host host;
    host.url = host.base = "https://example.org/page.html";
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    host.script_coming = [&](const std::string& url) { return coming.count(name(url)) > 0; };
    host.fetch_script = [&](const std::string& url, const std::string&, bool, std::function<void(std::optional<std::string>)> done) { asked[name(url)] = std::move(done); };
    PageScript script(*doc, host);
    script.begin([&](const std::string& url) -> std::optional<std::string> {
        const auto it = here.find(name(url));
        return it == here.end() ? std::nullopt : std::optional<std::string>(it->second);
    });
    const auto run = [&script] {
        for (int i = 0; i < 20; ++i)
            if (script.runSome(1000)) return true;
        return false;
    };
    EXPECT_FALSE(run());
    EXPECT_EQ(console, "a\ninline\n");
    EXPECT_TRUE(script.waitingForScript());
    // The last one first: it isn't its turn.
    here["d"] = "console.log('d')";
    EXPECT_FALSE(run());
    EXPECT_EQ(console, "a\ninline\n");
    ASSERT_EQ(asked.size(), 1u);
    coming.erase("b");
    asked["b"](std::nullopt);
    EXPECT_FALSE(script.waitingForScript());
    EXPECT_FALSE(run());
    EXPECT_EQ(console, "a\ninline\nno b\n");
    coming.erase("c");
    asked["c"]("console.log('c')");
    EXPECT_TRUE(run());
    EXPECT_EQ(console, "a\ninline\nno b\nc\nd\n");
}

// A <track> element's TextTrack: its kind, label and language from its attributes,
// disabled (cues null) unless it's the default, the same object each time, and in its
// video's textTracks, in order (svelte.dev's video read track.cues and textTracks[0].mode,
// undefined, and the page showed its error page).
TEST(Script, TrackElements) {
    auto doc = parseHtml(R"(<body><video id=v><track id=a kind=captions label=English srclang=en src=a.vtt default>
        <track id=b src=b.vtt><track id=c kind=nonsense></video><script>
        const v = document.getElementById('v'), a = document.getElementById('a'), b = document.getElementById('b'), out = [];
        out.push(a.track.kind + ' ' + a.track.label + ' ' + a.track.language + ' ' + a.track.mode + ' ' + (a.track.cues ? a.track.cues.length : 'none'));
        out.push(b.track.kind + ' ' + b.track.mode + ' ' + b.track.cues + ' ' + document.getElementById('c').kind);
        out.push(v.textTracks.length + ' ' + (v.textTracks[0] === a.track) + ' ' + (v.textTracks[1] === b.track) + ' ' + (a.track === a.track));
        v.textTracks[1].mode = 'showing';
        out.push(b.track.mode + ' ' + b.track.cues.length + ' ' + (b.track instanceof TextTrack) + ' ' + a.readyState + ' ' + HTMLTrackElement.LOADED + ' ' + a.srclang + ' ' + a.default);
        setTimeout(() => console.log('got ' + out.join('; ')), 0);
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 400 && console.find("got") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        script.tick();
    }
    EXPECT_EQ(console, "got captions English en showing 0; subtitles disabled null metadata; 3 true true true; showing 0 true 0 2 en true\n");
}

// new Text(data) and new Comment(data) make nodes (deno.com's Fresh runtime made its island
// markers with new Text("") and threw "Illegal constructor": its headline never showed).
TEST(Script, TextAndCommentConstructors) {
    auto doc = parseHtml(R"(<body><div id=d></div><script>
        const d = document.getElementById('d'), out = [];
        const t = new Text('hi'), e = new Text(), c = new Comment('note');
        d.appendChild(t); d.appendChild(c);
        out.push(t.nodeType + ' ' + t.data + ' [' + e.data + '] ' + (t instanceof Text) + ' ' + (t instanceof Node) + ' ' + d.textContent);
        out.push(c.nodeType + ' ' + c.data + ' ' + (c instanceof Comment) + ' ' + (Text.prototype.constructor === Text) + ' ' + (t.ownerDocument === document));
        try { new CharacterData(); out.push('made'); } catch (err) { out.push(err.name); }
        setTimeout(() => console.log('got ' + out.join('; ')), 0);
        </script>)");
    std::string console;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    for (int i = 0; i < 400 && console.find("got") == std::string::npos; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        script.tick();
    }
    EXPECT_EQ(console, "got 3 hi [] true true hi; 8 note true true true; TypeError\n");
}

// A Path2D filled again and again: the same pixels wherever it's moved, scaled, turned or
// added to (its flattened points are kept between fills: docker.com drew ~2000 a frame).
TEST(Script, Path2DFilledAgainAndMoved) {
    Page p(R"(<body><canvas id=c width=40 height=20></canvas><script>
        const c = document.getElementById('c'), x = c.getContext('2d');
        const px = (X, Y) => x.getImageData(X, Y, 1, 1).data[3] ? 1 : 0;
        const s = new Path2D('M0 0 L4 0 L4 4 L0 4 Z');
        const out = [];
        for (const [dx, dy] of [[0, 0], [10, 0], [20, 10]]) {
          x.clearRect(0, 0, 40, 20);
          x.setTransform(1, 0, 0, 1, dx, dy); x.fill(s);
          out.push('' + px(dx + 2, dy + 2) + px(dx + 6, dy + 2));
        }
        x.clearRect(0, 0, 40, 20);
        x.setTransform(2, 0, 0, 2, 10, 0); x.fill(s);        // scaled: 8 wide
        out.push('' + px(16, 6) + px(19, 6));
        s.rect(30, 0, 2, 2);                                  // added to: the new part filled too
        x.clearRect(0, 0, 40, 20);
        x.setTransform(1, 0, 0, 1, 0, 0); x.fill(s);
        out.push('' + px(2, 2) + px(31, 1));
        x.clearRect(0, 0, 40, 20);
        x.setTransform(1, 0, 0, 1, 0, 0); x.beginPath(); x.rect(0, 0, 40, 20); x.clip(s); x.fillRect(0, 0, 40, 20);
        out.push('' + px(2, 2) + px(10, 10));
        console.log(out.join(' '));
        </script>)");
    EXPECT_EQ(p.console, "log:10 10 10 10 11 10\n") << p.console;
}

// globalCompositeOperation: source-in keeps what's drawn only where there was something
// (and clears the rest), destination-out erases, restore() brings back the operation, and a
// name that isn't one is ignored (swift.org's swoops: a stroke, its picture drawn source-in).
TEST(Script, Canvas2dCompositeOperations) {
    Page p(R"(<body><canvas id=c width=20 height=10></canvas><script>
        const c = document.getElementById('c'), x = c.getContext('2d');
        const px = (X, Y) => Array.from(x.getImageData(X, Y, 1, 1).data).join(',');
        const out = [];
        x.fillStyle = '#ff0000'; x.fillRect(0, 0, 10, 10);          // the "stroke": left half
        x.save();
        x.globalCompositeOperation = 'source-in';
        x.fillStyle = '#0000ff'; x.fillRect(5, 0, 15, 10);          // the "picture": right 3/4
        out.push(px(2, 5), px(7, 5), px(15, 5), x.globalCompositeOperation);
        x.restore();
        out.push(x.globalCompositeOperation);
        x.globalCompositeOperation = 'nonsense';
        out.push(x.globalCompositeOperation);
        x.fillStyle = '#00ff00'; x.fillRect(0, 0, 4, 10);           // source over again
        x.globalCompositeOperation = 'destination-out';
        x.fillRect(0, 0, 2, 10);
        out.push(px(1, 5), px(3, 5), px(7, 5));
        console.log(out.join(' '));
        </script>)");
    EXPECT_EQ(p.console, "log:0,0,0,0 0,0,255,255 0,0,0,0 source-in source-over source-over 0,0,0,0 0,255,0,255 0,0,255,255\n") << p.console;
}

// Intl.getCanonicalLocales and supportedLocalesOf give tags in BCP 47's case, each once.
TEST(Script, IntlCanonicalLocales) {
    Page p(R"(<body><script>
        console.log(Intl.getCanonicalLocales(['EN-us', 'en-US', 'zh-hant-tw', 'DE-u-CO-phonebk', 'es-419']).join(' '),
                    Intl.NumberFormat.supportedLocalesOf('KO-kr').join(), Intl.getCanonicalLocales().length);
        </script>)");
    EXPECT_EQ(p.console, "log:en-US zh-Hant-TW de-u-co-phonebk es-419 ko-KR 0\n") << p.console;
}

TEST(Script, AnImportMapThatsWrittenWrong) {
    // (A bad \\u in it ended the program.)
    Page bad(R"(<body><script type=importmap>{"imports": {"\uzzzz": "/a.js"}}</script><script type=module>console.log('still here')</script>)");
    EXPECT_NE(bad.console.find("log:still here\n"), std::string::npos) << bad.console;
    Page good(R"(<body><script type=importmap>{"imports": {"\u0064\u0065p": "/vendor/dep.js"}}</script>
        <script type=module>import { dep } from 'dep'; console.log(typeof dep);</script>)");
    EXPECT_NE(good.console.find("log:string\n"), std::string::npos) << good.console;
}

TEST(Script, EveryNodeHasABaseURI) {
    // remix.run's import-map polyfill resolves against a <script>'s baseURI, once
    // HTMLScriptElement.supports('importmap') says it may.
    Page p(R"(<body><script>
        const s = document.querySelector('script');
        console.log(s.baseURI === document.baseURI, typeof document.createTextNode('x').baseURI, s.baseURI.length > 0,
                    HTMLScriptElement.supports.name, HTMLScriptElement.supports('importmap'), HTMLScriptElement.supports('speculationrules'));
        </script>)");
    EXPECT_EQ(p.console, "log:true string true supports true false\n") << p.console;
}

TEST(Script, ModuleFromABlobURL) {
    // remix.run's import-map polyfill imports each module from a blob: URL.
    Page p(R"(<body><script>
        const url = URL.createObjectURL(new Blob(['export default 6 * 7;'], { type: 'text/javascript' }));
        import(url).then(m => console.log(m.default), e => console.log('failed', e.message));
        import('blob:null/nothing').then(() => console.log('loaded?'), () => console.log('no blob'));
        </script>)");
    EXPECT_NE(p.console.find("log:42\n"), std::string::npos) << p.console;
    EXPECT_NE(p.console.find("log:no blob\n"), std::string::npos) << p.console;
}

// XPath, as Chromium answers it (htmx 2 builds one when it loads).
TEST(Script, XPathEvaluate) {
    Page p(R"XP(<body><div id="a" hx-on:click="x" class="c"><p lang="en-US">One <b>two</b></p><p>Three</p><!--note--></div><ul><li>1</li><li>2</li><li>3</li></ul>
<script>
const out = [];
const t = (e, type = 0) => { try { const r = document.evaluate(e, document, null, type, null);
  let v; switch (r.resultType) { case 1: v = r.numberValue; break; case 2: v = JSON.stringify(r.stringValue); break; case 3: v = r.booleanValue; break;
  case 4: case 5: { const a = []; let n; while (n = r.iterateNext()) a.push(n.nodeName + (n.nodeType === 2 ? '=' + n.value : '')); v = '[' + a.join(',') + ']'; break; }
  case 6: case 7: { const a = []; for (let i = 0; i < r.snapshotLength; i++) a.push(r.snapshotItem(i).nodeName); v = '{' + a.join(',') + '}'; break; }
  default: v = r.singleNodeValue && r.singleNodeValue.nodeName; } out.push(e + ' => ' + v); } catch (x) { out.push(e + ' !! ' + x.name); } };
t('.//*[@*[starts-with(name(), "hx-on:")]]');
t('//li[2]'); t('//li[last()]'); t('count(//li)'); t('//p[1]/b/text()'); t('string(//p)');
t('//ul/li[position() > 1]', 7); t('//b/ancestor::*', 7); t('(//li)[1]/following-sibling::li', 7); t('//li[3]/preceding-sibling::li[1]', 9);
t('//div/@*'); t('//p[lang("en")]', 9); t('sum(//li)'); t('1 + 2 * 3 - 4 div 2'); t('7 mod 3'); t('//comment()'); t('//li = 2'); t('//li != 2');
t('concat("a", 1, true())'); t('substring("12345", 2, 3)'); t('substring-before("a/b", "/")'); t('translate("abc", "ab", "B")');
t('normalize-space("  a   b ")'); t('//DIV/P', 7); t('id("a")/p', 7); t('//p | //b', 7); t('not(//nothing)'); t('round(2.5)'); t('-0.5 * 1');
t('//li[. = "2"]/..', 9); t('name(//div)'); t('local-name(//div/@class)'); t('string-length("héllo")'); t('//*[contains(@class, "c")]', 9);
t('//li['); t('foo(1)'); t('1 div 0'); t('number("x")'); t('//p[2]/self::p', 9); t('/', 9); t('/descendant::li[2]', 9);
console.log(out.join('\n'));
        </script>)XP");
    EXPECT_EQ(p.console, R"XP(log:.//*[@*[starts-with(name(), "hx-on:")]] => [DIV]
//li[2] => [LI]
//li[last()] => [LI]
count(//li) => 3
//p[1]/b/text() => [#text]
string(//p) => "One two"
//ul/li[position() > 1] => {LI,LI}
//b/ancestor::* => {HTML,BODY,DIV,P}
(//li)[1]/following-sibling::li => {LI,LI}
//li[3]/preceding-sibling::li[1] => LI
//div/@* => [id=a,hx-on:click=x,class=c]
//p[lang("en")] => null
sum(//li) => 6
1 + 2 * 3 - 4 div 2 => 5
7 mod 3 => 1
//comment() => [#comment]
//li = 2 => true
//li != 2 => true
concat("a", 1, true()) => "a1true"
substring("12345", 2, 3) => "234"
substring-before("a/b", "/") => "a"
translate("abc", "ab", "B") => "Bc"
normalize-space("  a   b ") => "a b"
//DIV/P => {P,P}
id("a")/p => {P,P}
//p | //b => {P,B,P}
not(//nothing) => true
round(2.5) => 3
-0.5 * 1 => -0.5
//li[. = "2"]/.. => UL
name(//div) => "div"
local-name(//div/@class) => "class"
string-length("héllo") => 5
//*[contains(@class, "c")] => DIV
//li[ !! SyntaxError
foo(1) !! SyntaxError
1 div 0 => Infinity
number("x") => NaN
//p[2]/self::p => P
/ => #document
/descendant::li[2] => LI
)XP") << p.console;
}

// WebSocket over the browser's host.web_socket: the address and protocols checked and
// handed on, messages both ways (text, and bytes as binaryType says), the page's close and
// the server's answer, and a connection that fails (an error, then the close).
TEST(Script, WebSocket) {
    auto doc = parseHtml(R"(<body><script>
        const out = [];
        try { new WebSocket('ftp://example.org/'); } catch (e) { out.push(e.name); }
        try { new WebSocket('ws://plain.test/'); } catch (e) { out.push(e.name); }
        try { new WebSocket('wss://a.test/', ['chat', 'chat']); } catch (e) { out.push(e.name); }
        try { new WebSocket('wss://a.test/', 'bad protocol'); } catch (e) { out.push(e.name); }
        const s = new WebSocket('/live?x=1', ['chat', 'v2']);
        out.push(s.url, s.readyState, s.protocol === '');
        try { s.send('early'); } catch (e) { out.push(e.name); }
        try { s.close(1001); } catch (e) { out.push(e.name); }
        s.binaryType = 'arraybuffer';
        s.onopen = () => { out.push('open:' + s.protocol + ':' + s.readyState); s.send('hi'); s.send(new Uint8Array([1, 2, 3])); };
        s.onmessage = (e) => {
          out.push('msg:' + (typeof e.data === 'string' ? e.data : new Uint8Array(e.data).join(',')) + ':' + e.origin);
          if (typeof e.data !== 'string') { s.close(1000, 'bye'); out.push(s.readyState); s.send('late'); out.push(s.bufferedAmount); }
        };
        s.addEventListener('close', (e) => out.push('close:' + e.code + ':' + e.reason + ':' + e.wasClean + ':' + s.readyState));
        const f = new WebSocket('wss://down.test/');
        f.onerror = () => out.push('error');
        f.onclose = (e) => { out.push('fclose:' + e.code + ':' + e.wasClean); console.log(out.join(' ')); };
        console.log(out.join(' '));
        </script>)");
    struct Fake : PageScript::Host::Socket {
        std::vector<std::string>* log;
        void send(bool binary, std::string data) override {
            std::string shown;
            for (unsigned char c : data) shown += binary ? std::to_string(c) + "," : std::string(1, static_cast<char>(c));
            log->push_back(std::string(binary ? "B:" : "T:") + shown);
        }
        void close(uint16_t code, std::string reason) override { log->push_back("C:" + std::to_string(code) + ":" + reason); }
    };
    std::string console;
    std::vector<std::string> asked, sent;
    std::vector<std::function<void(PageScript::Host::SocketEvent)>> events;
    PageScript::Host host;
    host.url = "https://example.org/page.html";
    host.base = host.url;
    host.console = [&console](std::string_view, const std::string& text) { console += text + "\n"; };
    host.web_socket = [&](const std::string& url, const std::string& origin, const std::string& protocols,
                          std::function<void(PageScript::Host::SocketEvent)> event) -> std::shared_ptr<PageScript::Host::Socket> {
        asked.push_back(url + " " + origin + " [" + protocols + "]");
        events.push_back(std::move(event));
        auto f = std::make_shared<Fake>();
        f->log = &sent;
        return f;
    };
    PageScript script(*doc, host);
    script.run([](const std::string&) { return std::nullopt; });
    EXPECT_EQ(console, "SyntaxError SecurityError SyntaxError SyntaxError wss://example.org/live?x=1 0 true InvalidStateError InvalidAccessError\n");
    ASSERT_EQ(asked.size(), 2u);
    EXPECT_EQ(asked[0], "wss://example.org/live?x=1 https://example.org [chat,v2]");
    EXPECT_EQ(asked[1], "wss://down.test/ https://example.org []");
    console.clear();
    using E = PageScript::Host::SocketEvent;
    E open;
    open.kind = E::Open;
    open.data = "v2";
    events[0](open);
    E text;
    text.kind = E::Message;
    text.data = "hello";
    events[0](text);
    E bytes;
    bytes.kind = E::Message;
    bytes.binary = true;
    bytes.data = std::string("\x04\x05", 2);
    events[0](bytes);
    E closed;
    closed.code = 1000;
    closed.data = "bye";
    closed.clean = true;
    events[0](closed);
    events[1](E{});   // (1006, not clean)
    EXPECT_EQ(sent, (std::vector<std::string>{"T:hi", "B:1,2,3,", "C:1000:bye"}));
    EXPECT_EQ(console, "SyntaxError SecurityError SyntaxError SyntaxError wss://example.org/live?x=1 0 true InvalidStateError InvalidAccessError "
                       "open:v2:1 msg:hello:wss://example.org msg:4,5:wss://example.org 2 4 close:1000:bye:true:3 error fclose:1006:false\n");
}

TEST(Script, TheLanguageThePersonReads) {
    const char* page = "<!DOCTYPE html><body><script>console.log(navigator.language, navigator.languages.join(), (1234.5).toLocaleString());</script>";
    for (const auto& [language, said] : std::vector<std::pair<std::string, std::string>>{
             {"ko", "log:ko-KR ko-KR,ko,en-US 1,234.5\n"}, {"ja", "log:en-US en-US,en 1,234.5\n"}, {"", "log:en-US en-US,en 1,234.5\n"}}) {
        PageScript::setLanguage(language);
        Page p(page);
        EXPECT_EQ(p.console, said) << language;
    }
}

TEST(Script, APageMayRefuseSelecting) {
    Page p("<!DOCTYPE html><body><p id=a onselectstart='return false'>a</p><p id=b>b</p><script>document.onselectstart = (e) => console.log(e.type, e.target.id, e.cancelable, e.defaultPrevented);</script>");
    EXPECT_FALSE(p.script->selectionStarts(p.byId("a")));
    EXPECT_TRUE(p.script->selectionStarts(p.byId("b")));
    EXPECT_TRUE(p.script->selectionStarts(nullptr));
    EXPECT_EQ(p.console, "log:selectstart a true true\nlog:selectstart b true false\n");
}

TEST(Script, CookiesOneAtATime) {
    Page p(R"HTML(<!DOCTYPE html><body><form><button id=a type=button></button><button id=b></button><button id=c></button></form><script>
        (async () => {
          cookieStore.onchange = (e) => console.log('change', e.changed.map((c) => c.name + '=' + c.value).join(), e.deleted.map((c) => c.name).join());
          await cookieStore.set('one', '1');
          await cookieStore.set({ name: 'two', value: '2' });
          console.log((await cookieStore.get('one')).value, (await cookieStore.getAll()).length, await cookieStore.get('three'), document.cookie);
          await cookieStore.delete('one');
          console.log(document.cookie);
          try { await cookieStore.set('a;b', '1'); } catch (e) { console.log(e.name); }
        })();
        console.log(['a', 'b', 'c'].map((i) => Number(document.getElementById(i).matches(':default'))).join(''), typeof document.body.scrollIntoViewIfNeeded);
        </script>)HTML");
    for (int i = 0; i < 50; ++i) p.script->tick();
    EXPECT_EQ(p.console, "log:010 function\nlog:1 2 null one=1; two=2\nlog:two=2\nlog:TypeError\nlog:change one=1 \nlog:change two=2 \nlog:change  one\n");
}

// Till a page has nothing left to do, a little while at most.
static void settle(Page& p) {
    for (int i = 0; i < 200; ++i) p.script->tick();
}

TEST(WebAudio, APagesSoundMadeInMemory) {
    Page p(R"HTML(<!DOCTYPE html><body><script>
        console.log(typeof AudioContext, 'AudioContext' in window, webkitAudioContext === AudioContext, Object.keys(window).includes('AudioContext'));
        (async () => {
          const c = new OfflineAudioContext(2, 4000, 8000);
          const b = c.createBuffer(1, 100, 8000);
          b.getChannelData(0).fill(1);
          const s = c.createBufferSource(), g = new GainNode(c, { gain: 0.5 });
          s.buffer = b;
          console.log(s.connect(g).connect(c.destination) === c.destination, g.gain.value, g.gain.defaultValue, String(g), c.state);
          s.onended = (e) => console.log('ended', e.target === s);
          c.oncomplete = (e) => console.log('complete', e.renderedBuffer.length, c.state);
          s.start(0.01);
          const r = await c.startRendering();
          const l = r.getChannelData(0);
          console.log(r.numberOfChannels, r.duration, r.sampleRate, l[79], l[80], l[179], l[180], r.getChannelData(1)[100]);
          const part = new Float32Array(2);
          r.copyFromChannel(part, 0, 79);
          console.log([...part].join(), c.currentTime);
        })();
        </script>)HTML");
    settle(p);
    EXPECT_EQ(p.console, "log:function true true false\nlog:true 0.5 1 [object GainNode] suspended\nlog:ended true\nlog:2 0.5 8000 0 0.5 0.5 0 0.5\nlog:0,0.5 0.512\nlog:complete 4000 closed\n");
}

TEST(WebAudio, HeardOnceThePageIsClicked) {
    static std::function<void(int16_t*, size_t, int)> fill;
    static bool may = false;
    static std::string outs;
    struct Out : PageScript::Host::AudioOut {
        ~Out() override { outs += "gone "; }
        void pause(bool on) override { outs += on ? "held " : "on "; }
    };
    Page::more = [](PageScript::Host& host) {
        host.audio_out = [](std::function<void(int16_t*, size_t, int)> f) -> std::shared_ptr<PageScript::Host::AudioOut> {
            if (!may) return nullptr;
            fill = std::move(f);
            outs += "opened ";
            return std::make_shared<Out>();
        };
        host.decode_audio = [](std::string bytes, int rate, std::function<void(std::optional<std::vector<std::vector<float>>>)> done) {
            if (bytes == "good") done(std::vector<std::vector<float>>{std::vector<float>(static_cast<size_t>(rate / 10), 0.25f)});
            else done(std::nullopt);
        };
    };
    {
        Page p(R"HTML(<!DOCTYPE html><body><button id=b>x</button><button id=e onclick="over()">y</button><script>
            const over = () => c.suspend().then(() => { console.log(c.state); return c.resume(); }).then(() => c.close()).then(() => console.log(c.state, c.currentTime > 0.1));
            const c = new AudioContext();
            c.onstatechange = () => console.log('state', c.state);
            console.log(c.state, c.sampleRate, c.currentTime);
            c.resume().then(() => console.log('resumed', c.state));
            const bytes = (s) => new TextEncoder().encode(s).buffer;
            const file = bytes('good');
            c.decodeAudioData(file).then((b) => {
              console.log(b.duration, b.numberOfChannels, file.byteLength);
              const s = c.createBufferSource();
              s.buffer = b; s.connect(c.destination); s.onended = () => console.log('ended'); s.start();
            });
            c.decodeAudioData(bytes('bad'), () => console.log('?'), (e) => console.log(e.name)).catch((e) => console.log('caught', e.name));
            </script>)HTML");
        settle(p);
        EXPECT_EQ(p.console, "log:suspended 44100 0\nlog:0.1 1 0\nlog:caught EncodingError\nlog:EncodingError\n");
        p.console.clear();
        may = true;
        p.script->click(p.byId("b"), 5, 5);
        settle(p);
        EXPECT_EQ(p.console, "log:state running\nlog:resumed running\n");
        EXPECT_EQ(outs, "opened ");
        std::vector<int16_t> pcm(2 * 8820);
        std::thread sound([&] { fill(pcm.data(), 8820, 44100); });   // (its own thread's)
        sound.join();
        EXPECT_EQ(8192, pcm[2 * 100]);
        EXPECT_EQ(8192, pcm[2 * 100 + 1]);
        EXPECT_EQ(0, pcm[2 * 8000]);
        p.console.clear();
        settle(p);
        EXPECT_EQ(p.console, "log:ended\n");
        p.console.clear();
        p.script->click(p.byId("e"), 5, 5);
        settle(p);
        EXPECT_EQ(p.console, "log:state suspended\nlog:suspended\nlog:state running\nlog:state closed\nlog:closed true\n") << outs;
        EXPECT_EQ(outs, "opened held on gone ");
    }
    Page::more = nullptr;
    fill = nullptr;
}

// What a page keeps of the files decoded for it is bounded, and what it lets go of isn't counted.
TEST(WebAudio, DecodedFilesHaveABound) {
    Page::more = [](PageScript::Host& host) {
        host.decode_audio = [](std::string, int, std::function<void(std::optional<std::vector<std::vector<float>>>)> done) {
            done(std::vector<std::vector<float>>{std::vector<float>(50u << 20)});   // (200 MB)
        };
    };
    {
        Page p(R"HTML(<!DOCTYPE html><body><button id=k>x</button><button id=l>y</button><script>
            const c = new OfflineAudioContext(1, 128, 44100), kept = [];
            const load = async (keep) => { try { const b = await c.decodeAudioData(new ArrayBuffer(4)); if (keep) kept.push(b); console.log('ok'); } catch (e) { console.log(e.name); } };
            k.onclick = () => load(true); l.onclick = () => load(false);
            try { new OfflineAudioContext(8, 1e9, 44100); } catch (e) { console.log(e.name); }
            </script>)HTML");
        for (int i = 0; i < 4; ++i) p.script->click(p.byId("l"), 5, 5), settle(p);
        EXPECT_EQ(p.console, "log:NotSupportedError\nlog:ok\nlog:ok\nlog:ok\nlog:ok\n");
        p.console.clear();
        for (int i = 0; i < 3; ++i) p.script->click(p.byId("k"), 5, 5), settle(p);
        EXPECT_EQ(p.console, "log:ok\nlog:ok\nwarn:A sound file wasn't decoded: this page keeps too many already.\nlog:EncodingError\n");
    }
    Page::more = nullptr;
}

// What's kept of a half filled form: what whoever's at the page did, from the first letter on, not
// what its scripts did; and no password that's been shown.
TEST(Script, HalfFilledForms) {
    Page p(R"HTML(<!DOCTYPE html><body><input id=typed name=typed><input id=script name=script><input id=box type=checkbox name=box><input id=other type=checkbox name=other>
        <input id=pw type=password name=q><script>
        document.getElementById('script').value = 'by the script'; other.click(); pw.type = 'text';
        </script>)HTML");
    p.forms.setValue(p.byId("typed"), "hel");
    p.script->typed(p.byId("typed"), "he", "insertText", "l");
    p.forms.setValue(p.byId("pw"), "hunter2");
    p.script->typed(p.byId("pw"), "", "insertText", "2");
    p.script->click(p.byId("box"), 5, 5);
    const std::string kept = formSnapshot(p.doc->root(), p.forms);
    EXPECT_NE(kept.find("hel"), std::string::npos);
    EXPECT_NE(kept.find("box"), std::string::npos);
    EXPECT_EQ(kept.find("by the script"), std::string::npos);
    EXPECT_EQ(kept.find("other"), std::string::npos);
    EXPECT_EQ(kept.find("hunter2"), std::string::npos);
}

TEST(WebAudio, FilesWaitingHaveABound) {
    using Done = std::function<void(std::optional<std::vector<std::vector<float>>>)>;
    static std::vector<Done> asked;
    Page::more = [](PageScript::Host& host) {
        host.decode_audio = [](std::string, int, Done done) { asked.push_back(std::move(done)); };
    };
    {
        Page p(R"HTML(<!DOCTYPE html><body><button id=k>x</button><script>
            const c = new OfflineAudioContext(1, 128, 44100);
            k.onclick = async () => { try { await c.decodeAudioData(new ArrayBuffer(100 << 20)); console.log('ok'); } catch (e) { console.log(e.name); } };
            </script>)HTML");
        for (int i = 0; i < 3; ++i) p.script->click(p.byId("k"), 5, 5), settle(p);
        EXPECT_EQ(asked.size(), 2u);
        EXPECT_EQ(p.console, "warn:A sound file wasn't decoded: this page has too many waiting already.\nlog:EncodingError\n");
        p.console.clear();
        asked[0](std::vector<std::vector<float>>{{0.5f}});   // one's done: there's room for one more
        settle(p);
        p.script->click(p.byId("k"), 5, 5), settle(p);
        EXPECT_EQ(asked.size(), 3u);
        EXPECT_EQ(p.console, "log:ok\n");
        asked.clear();
    }
    Page::more = nullptr;
}

TEST(WebAudio, WhatAPageGetsWrong) {
    Page p(R"HTML(<!DOCTYPE html><body><script>
        const c = new OfflineAudioContext(1, 128, 44100), d = new OfflineAudioContext(1, 128, 44100);
        const says = (f) => { try { console.log('no error', f()); } catch (e) { console.log(e.name); } };
        says(() => new AudioNode());
        says(() => c.createGain().connect(d.destination));
        says(() => c.createGain().connect({}));
        says(() => c.createOscillator().stop());
        says(() => { const o = c.createOscillator(); o.start(); o.start(); });
        says(() => { c.createOscillator().type = 'custom'; });
        says(() => { const o = c.createOscillator(); o.type = 'nonsense'; return o.type; });
        says(() => { c.createGain().gain.value = NaN; });
        says(() => c.createGain().gain.exponentialRampToValueAtTime(0, 1));
        says(() => c.createBuffer(0, 1, 44100));
        says(() => { c.createAnalyser().fftSize = 100; });
        says(() => c.createStereoPanner().channelCount = 3);
        says(() => AudioContext());
        says(() => c.createDelay(-1));
        says(() => c.createBiquadFilter().frequency.maxValue);
        says(() => c.createGain().gain.setValueAtTime(1, 0).linearRampToValueAtTime(2, 1) instanceof AudioParam);
        window.AudioContext = 5; console.log(AudioContext, typeof webkitAudioContext);
        </script>)HTML");
    EXPECT_EQ(p.console, "log:TypeError\nlog:InvalidAccessError\nlog:TypeError\nlog:InvalidStateError\nlog:InvalidStateError\nlog:InvalidStateError\nlog:no error sine\nlog:TypeError\n"
                         "log:RangeError\nlog:NotSupportedError\nlog:IndexSizeError\nlog:NotSupportedError\nlog:TypeError\nlog:NotSupportedError\nlog:no error 22050\nlog:no error true\nlog:5 function\n");
}

// The window gets to draw a video between many short tasks, not only within a long one: each
// task's steps are counted from none.
TEST(Script, TheWindowBreathesBetweenShortTasks) {
    Page p("<body><script>for (let i = 0; i < 40; i++) setTimeout(() => {}, 0);</script>");
    p.breaths = 0;
    for (int i = 0; i < 40 && p.script->busy(); ++i) p.script->tick();
    EXPECT_GE(p.breaths, 40);
    Page q("<body><script>setTimeout(() => { for (let i = 0; i < 400; i++) queueMicrotask(() => {}); }, 0);</script>");
    q.breaths = 0;
    for (int i = 0; i < 5 && q.script->busy(); ++i) q.script->tick();
    EXPECT_GE(q.breaths, 20);
}
