// Web Workers: each its own script engine, on its own thread.
//
// A worker is a PageScript of its own (on an empty document) on a thread of its own: the
// engine keeps what it shares in thread_local state, and no value of one engine is ever
// touched by another. What crosses is a message's wire (the prelude's wire.encode: a flat
// list of primitives and ArrayBuffers), copied out of the one engine into plain C++ and
// into the other as new values. Each side has an inbox, jobs run by its own thread: the
// page's are run as tick() comes round (host.wake brings it), a worker's by its loop.
// What a worker asks of the browser (fetch) goes by way of its page, on the page's thread,
// and the answer comes back to the worker's inbox.

#include "script_impl.h"

#include <future>

namespace fbx::xweb {

namespace {

PropertyKey indexKey(uint64_t i) {
    std::u16string k;
    for (const char c : std::to_string(i)) k += static_cast<char16_t>(c);
    return PropertyKey(std::move(k));
}

// Port ends' ids, to and from a script's array of numbers.
Value idsTo(Runtime& rt, const std::vector<uint64_t>& ids) {
    std::vector<Value> out;
    for (const uint64_t id : ids) out.push_back(Value::number(static_cast<double>(id)));
    return Value::object(rt.newArray(std::move(out)));
}
uint64_t idFrom(const Value& v) {
    return v.isNumber() && v.asNumber() >= 1 && v.asNumber() < 9e15 ? static_cast<uint64_t>(v.asNumber()) : 0;
}
std::vector<uint64_t> idsFrom(Runtime& rt, const Value& v) {
    std::vector<uint64_t> ids;
    if (!v.isObject()) return ids;
    const uint64_t n = std::min<uint64_t>(rt.lengthOf(v.asObject()), 64);
    for (uint64_t i = 0; i < n; ++i) ids.push_back(idFrom(rt.get(v, indexKey(i))));
    return ids;
}

}  // namespace

// A wire, read out of this engine (it's an array the prelude made).
std::optional<Wire> wireFrom(Runtime& rt, const Value& v) {
    if (!v.isObject()) return std::nullopt;
    Object* a = v.asObject();
    const uint64_t n = rt.lengthOf(a);
    Wire w;
    w.reserve(n);
    for (uint64_t i = 0; i < n; ++i) {
        const Value x = rt.get(v, indexKey(i));
        WireItem item;
        if (x.isUndefined()) item.kind = WireItem::Undefined;
        else if (x.isNull()) item.kind = WireItem::Null;
        else if (x.isBoolean()) item.kind = WireItem::Boolean, item.number = x.asBoolean() ? 1 : 0;
        else if (x.isNumber()) item.kind = WireItem::Number, item.number = x.asNumber();
        else if (x.isString()) item.kind = WireItem::String, item.text = x.asString();
        else if (x.isObject() && rt.bufferBytes(x, item.bytes)) item.kind = WireItem::Buffer;
        else return std::nullopt;
        w.push_back(std::move(item));
    }
    return w;
}

// The same, made again in this engine: its strings and buffers new.
Value wireTo(Runtime& rt, const Wire& w) {
    std::vector<Value> out;
    out.reserve(w.size());
    for (const WireItem& item : w) {
        switch (item.kind) {
            case WireItem::Undefined: out.push_back(Value::undefined()); break;
            case WireItem::Null: out.push_back(Value::null()); break;
            case WireItem::Boolean: out.push_back(Value::boolean(item.number != 0)); break;
            case WireItem::Number: out.push_back(Value::number(item.number)); break;
            case WireItem::String: out.push_back(Value::string(item.text)); break;
            case WireItem::Buffer: out.push_back(Value::object(rt.newArrayBuffer(item.bytes))); break;
        }
    }
    return Value::object(rt.newArray(std::move(out)));
}

// The transferred ArrayBuffers: left detached, as moved ones are (their bytes went with the message).
void detachAll(Runtime& rt, const Value& list) {
    if (!list.isObject()) return;
    const uint64_t n = rt.lengthOf(list.asObject());
    for (uint64_t i = 0; i < n && i < 4096; ++i) (void)rt.detachArrayBuffer(rt.get(list, indexKey(i)));
}

namespace {

// What a worker's scope is, past the prelude a page has: run once it's evaluated.
constexpr const char* kWorkerScope = R"JS(
(function (global) {
  const toParent = __xwebWorkerToParent, closeNative = __xwebWorkerClose, wire = __xwebWire, name = __xwebWorkerName;
  for (const k of ['__xwebWorkerToParent', '__xwebWorkerClose', '__xwebWorkerName']) delete global[k];
  // Not a window: what only a window has goes (code tells where it runs by these).
  for (const k of ['window', 'document', 'top', 'parent', 'frames', 'opener', 'frameElement', 'localStorage', 'sessionStorage',
                   'alert', 'confirm', 'prompt', 'print', 'open', 'history', 'customElements', 'visualViewport', 'screen', 'History', 'Screen',
                   'ScreenOrientation', 'VisualViewport',
                   'innerWidth', 'innerHeight', 'outerWidth', 'outerHeight', 'devicePixelRatio', 'scrollX', 'scrollY',
                   'pageXOffset', 'pageYOffset'])
    try { delete global[k]; } catch (e) {}
  const define = (k, value) => Object.defineProperty(global, k, { value, writable: true, configurable: true, enumerable: true });
  class WorkerGlobalScope extends EventTarget {
    constructor() { super(); throw new TypeError('Illegal constructor'); }
    static [Symbol.hasInstance](v) { return v === global; }
  }
  class DedicatedWorkerGlobalScope extends WorkerGlobalScope {
    static [Symbol.hasInstance](v) { return v === global; }
  }
  for (const [k, v] of [['WorkerGlobalScope', WorkerGlobalScope], ['DedicatedWorkerGlobalScope', DedicatedWorkerGlobalScope]])
    Object.defineProperty(global, k, { value: v, writable: true, configurable: true, enumerable: false });
  // Its global is a worker scope, not a window: not the window's lookup of elements by
  // their id either (that has no document here: a name not defined threw).
  try { Object.setPrototypeOf(global, DedicatedWorkerGlobalScope.prototype); } catch (e) {}
  try { delete global.Window; } catch (e) {}
  define('name', name);
  define('postMessage', function postMessage(message, transfer) {
    const list = Array.isArray(transfer) ? transfer : (transfer && transfer.transfer) || [];
    const ports = wire.portsOf(transfer);
    toParent(wire.encode(message, ports), list, ports.map(wire.sendPort));
  });
  define('close', function close() { closeNative(); });
  // (Sixty times a second, each time's callbacks together.)
  const waiting = new Map();
  let frame = 0, timer = 0;
  define('requestAnimationFrame', function requestAnimationFrame(callback) {
    if (typeof callback !== 'function') throw new TypeError('requestAnimationFrame needs a function');
    waiting.set(++frame, callback);
    if (!timer) timer = setTimeout(() => {
      timer = 0;
      const now = performance.now(), due = [...waiting.keys()];
      for (const id of due) {
        const f = waiting.get(id);
        if (!waiting.delete(id)) continue;
        try { f(now); } catch (e) { reportError(e); }
      }
    }, 1000 / 60 - performance.now() % (1000 / 60));
    return frame;
  });
  define('cancelAnimationFrame', function cancelAnimationFrame(id) { waiting.delete(Number(id)); });
  define('importScripts', function importScripts(...urls) {
    for (const u of urls) {
      const href = new URL(String(u), location.href).href;
      const x = new XMLHttpRequest();
      x.open('GET', href, false);
      x.send();
      if (x.status && (x.status < 200 || x.status >= 300)) throw new DOMException("Failed to execute 'importScripts' on 'WorkerGlobalScope': The script at '" + href + "' failed to load.", 'NetworkError');
      (0, eval)(x.responseText);
    }
  });
  Object.defineProperty(global, '__xwebWorkerReceive', { value: (items, ids) => {
    const ports = ids.map(wire.takePort);
    let data;
    try { data = wire.decode(items, ports); } catch (e) { global.dispatchEvent(new MessageEvent('messageerror', {})); return; }
    global.dispatchEvent(new MessageEvent('message', { data, origin: '', lastEventId: '', ports }));
  }, configurable: true });
  define('onmessage', null);
  define('onmessageerror', null);
})(this);
)JS";

}  // namespace

// Calls a function the prelude left on the global (it's there by name: nothing to root).
void PageScript::Impl::callGlobal(const char16_t* name, std::vector<Value> args) {
    const Value fn = rt.get(Value::object(rt.global()), PropertyKey(name));
    if (rt.isCallable(fn)) rt.call(fn, Value::undefined(), args);
}

PageScript::Impl::WorkerThread::~WorkerThread() {
    inbox->stop = true;
    inbox->cv.notify_all();
    if (thread.joinable()) thread.join();
}

void PageScript::Impl::Inbox::post(std::function<void(Impl&)> job) {
    {
        std::lock_guard<std::mutex> lock(mu);
        if (stop) return;
        jobs.push_back(std::move(job));
        ++count;
    }
    cv.notify_all();
    if (wake) wake();
}

void PageScript::Impl::drainInbox() {
    if (inbox->count.load() == 0) return;
    std::deque<std::function<void(Impl&)>> jobs;
    {
        std::lock_guard<std::mutex> lock(inbox->mu);
        jobs.swap(inbox->jobs);
        inbox->count = 0;
    }
    for (auto& job : jobs) {
        task([&] { job(*this); });
        drainMicrotasks();
    }
    dirty = true;
}

// A worker's life: made, its script run, then its inbox and timers until it's closed or
// terminated. All on its own thread, the PageScript too.
void PageScript::Impl::runWorker(std::shared_ptr<Inbox> parent, std::shared_ptr<Inbox> own, int id, std::string url, std::string source,
                                 std::string name, bool module) {
    const auto toParent = [parent, own](std::function<void(Impl&)> job) {
        if (!own->stop) parent->post(std::move(job));
    };
    std::unique_ptr<Document> doc = parseHtml("");
    Host h;
    h.url = url;
    h.base = url;
    h.worker = true;
    h.console = [toParent, id](std::string_view level, const std::string& text) {
        // What escaped one of its tasks (Impl::task reports it so): the Worker's "error" too.
        const bool uncaught = level == "error" && text.starts_with("Uncaught ");
        toParent([level = std::string(level), text, uncaught, id](Impl& p) {
            if (p.host.console) p.host.console(level, "[worker] " + text);
            if (uncaught) p.callGlobal(u"__xwebWorkerEvent", {Value::number(id), Value::string(u"error"), Value::string(js::utf16(text.substr(9)))});
        });
    };
    h.breathe = [own] {
        if (own->stop) throw js::Terminated{"the worker was terminated"};
    };
    h.fetch = [toParent, own](const Host::Request& req, std::function<void(Host::Response)> done) {
        toParent([req, done, own](Impl& p) {
            if (!p.host.fetch) {
                Host::Response r;
                r.error = "no network";
                own->post([done, r](Impl&) { done(r); });
                return;
            }
            p.host.fetch(req, [own, done](Host::Response r) { own->post([done, r = std::move(r)](Impl&) { done(r); }); });
        });
    };
    h.fetch_sync = [toParent, own, parent](const Host::Request& req) -> std::optional<Host::Response> {
        auto answer = std::make_shared<std::promise<std::optional<Host::Response>>>();
        std::future<std::optional<Host::Response>> got = answer->get_future();
        toParent([req, answer](Impl& p) { answer->set_value(p.host.fetch_sync ? p.host.fetch_sync(req) : std::nullopt); });
        while (got.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
            if (own->stop) throw js::Terminated{"the worker was terminated"};
            if (parent->stop) return std::nullopt;
        }
        try {
            return got.get();
        } catch (...) {
            return std::nullopt;   // (its page went first)
        }
    };
    // Text on its canvases: drawn by the page's thread, which has the fonts.
    // (And pictures' files, by the page's decoders.)
    h.decode_image = [toParent, own, parent](const std::string& bytes, const std::string& type) -> std::shared_ptr<const Raster> {
        auto answer = std::make_shared<std::promise<std::shared_ptr<const Raster>>>();
        auto got = answer->get_future();
        toParent([=](Impl& p) { answer->set_value(p.host.decode_image ? p.host.decode_image(bytes, type) : nullptr); });
        while (got.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
            if (own->stop) throw js::Terminated{"the worker was terminated"};
            if (parent->stop) return nullptr;
        }
        try {
            return got.get();
        } catch (...) {
            return nullptr;   // (its page went first)
        }
    };
    h.canvas_text = [toParent, own, parent](const std::string& text, const std::string& font, float scale, bool render) -> std::optional<Host::CanvasText> {
        auto answer = std::make_shared<std::promise<std::optional<Host::CanvasText>>>();
        auto got = answer->get_future();
        toParent([=](Impl& p) { answer->set_value(p.host.canvas_text ? p.host.canvas_text(text, font, scale, render) : std::nullopt); });
        while (got.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready) {
            if (own->stop) throw js::Terminated{"the worker was terminated"};
            if (parent->stop) return std::nullopt;
        }
        try {
            return got.get();
        } catch (...) {
            return std::nullopt;   // (its page went first)
        }
    };
    // Modules (its own script's imports, and import()), by its page's way.
    // (Who waits for each stays here: what's this engine's is only touched on its thread.)
    struct Waiting {
        std::map<int, std::function<void(std::optional<std::string>)>> by_id;
        int last = 0;
    };
    const auto waiting = std::make_shared<Waiting>();
    struct Forget { Waiting& w; ~Forget() { w.by_id.clear(); } } forget{*waiting};
    h.fetch_script = [toParent, own, waiting](const std::string& from, const std::string& charset, bool is_module, std::function<void(std::optional<std::string>)> done) {
        const int ask = ++waiting->last;
        waiting->by_id[ask] = std::move(done);
        toParent([from, charset, is_module, own, waiting, ask](Impl& p) {
            const auto answer = [own, waiting, ask](std::optional<std::string> got) {
                own->post([waiting, ask, got = std::move(got)](Impl&) {
                    if (auto who = waiting->by_id.extract(ask)) who.mapped()(got);
                });
            };
            if (from.starts_with("blob:")) answer(p.blobText(from));   // (one the page made)
            else if (p.host.fetch_script) p.host.fetch_script(from, charset, is_module, answer);
            else answer(std::nullopt);
        });
    };
    // IndexedDB: its page's, asked there.
    struct Asked {
        std::map<int, std::function<void(std::optional<std::string>)>> by_id;
        int last = 0;
    };
    const auto asked = std::make_shared<Asked>();
    struct ForgetAsked { Asked& w; ~ForgetAsked() { w.by_id.clear(); } } forget_asked{*asked};
    h.idb = [toParent, own, asked](const std::string&, std::string request, std::function<void(std::optional<std::string>)> done) {
        const int ask = ++asked->last;
        asked->by_id[ask] = std::move(done);
        toParent([own, asked, ask, request = std::move(request)](Impl& p) {
            p.askIdbStore(request, [own, asked, ask](std::optional<std::string> got) {
                own->post([asked, ask, got = std::move(got)](Impl&) {
                    if (auto who = asked->by_id.extract(ask)) who.mapped()(got);
                });
            });
        });
    };
    PageScript script(*doc, std::move(h));
    Impl& s = *script.impl_;
    s.inbox = own;
    s.parent = parent;
    s.worker_id = id;
    s.rt.method(s.rt.global(), u"__xwebWorkerToParent", 3, [toParent, own, id](Runtime& rt, const Value&, Args a) {
        std::optional<Wire> w = wireFrom(rt, arg(a, 0));
        if (!w) rt.throwError("TypeError", "a message that couldn't be sent");
        auto m = std::make_shared<CrossMessage>();
        m->items = std::move(*w);
        PortHub::get().release(idsFrom(rt, arg(a, 2)), own, *m);
        detachAll(rt, arg(a, 1));
        toParent([id, m](Impl& p) {
            PortHub::get().claim(*m, p.inbox);
            p.callGlobal(u"__xwebWorkerEvent", {Value::number(id), Value::string(u"message"), wireTo(p.rt, m->items), idsTo(p.rt, m->ports)});
        });
        return Value::undefined();
    });
    s.rt.method(s.rt.global(), u"__xwebWorkerClose", 0, [&s](Runtime&, const Value&, Args) {
        s.worker_closing = true;
        return Value::undefined();
    });
    s.rt.put(s.rt.global(), u"__xwebWorkerName", Value::string(js::utf16(name)));
    s.task([&] {
        const Runtime::Result r = s.rt.evaluate(kWorkerScope, "worker scope", false);
        if (!r.ok) s.report("the worker's scope failed: " + r.error);
    });
    // Its script, then what came for it meanwhile.
    s.task([&] {
        if (module) {
            // (What's sent to it waits till its imports have come and it has run.)
            s.worker_loading = true;
            s.rt.evaluateModule(source, url, [&s](Runtime::Result r) {
                if (!r.ok) s.report("Uncaught " + r.error + r.where);
                s.worker_loading = false;
                for (auto& m : std::exchange(s.worker_waiting, {})) toWorker(*s.inbox, std::move(m));
            });
            return;
        }
        const Runtime::Result r = s.rt.evaluate(source, url, false);
        if (!r.ok) s.report("Uncaught " + r.error + r.where);   // (the Worker's "error": see h.console)
    });
    s.drainMicrotasks();
    while (!own->stop && !s.worker_closing) {
        script.tick(false);
        if (s.worker_closing) break;
        // What it drew on canvases of the page's (transferControlToOffscreen), shown there.
        if (std::exchange(s.canvas_drawn, false)) s.task([&] { s.callGlobal(u"__xwebCommit", {}); });
        std::unique_lock<std::mutex> lock(own->mu);
        const auto ready = [&] { return own->stop || own->count.load() > 0; };
        if (ready()) continue;
        if (const std::optional<double> due = script.dueIn()) {
            if (*due > 0) own->cv.wait_for(lock, std::chrono::duration<double, std::milli>(std::min(*due, 60000.0)), ready);
        } else {
            own->cv.wait(lock, ready);
        }
    }
    own->stop = true;
    // Its own workers stop with it (the Impl's going does that), then it.
}

PageScript::Impl::PortHub& PageScript::Impl::PortHub::get() {
    static auto* hub = new PortHub;   // (never destroyed: messages may outlive main)
    return *hub;
}

bool PageScript::Impl::PortHub::owns(uint64_t id, const std::shared_ptr<Inbox>& by) {
    std::lock_guard lock(mu);
    const auto it = ends.find(id);
    return it != ends.end() && !it->second.transit && it->second.owner.lock() == by;
}

std::pair<uint64_t, uint64_t> PageScript::Impl::PortHub::pair(const std::shared_ptr<Inbox>& by) {
    std::lock_guard lock(mu);
    if (ends.size() >= 1024) {
        // Those of pages that have gone.
        std::vector<uint64_t> gone;
        for (const auto& [id, e] : ends)
            if (!e.transit && e.owner.expired()) gone.push_back(id);
        for (const uint64_t id : gone) close(id);
        if (ends.size() >= 16384) return {0, 0};
    }
    const uint64_t a = ++last, b = ++last;
    ends[a].peer = b;
    ends[b].peer = a;
    ends[a].owner = ends[b].owner = by;
    return {a, b};
}

// To end `id`: its engine's inbox, or kept for where it's going.
void PageScript::Impl::PortHub::deliver(uint64_t id, std::shared_ptr<const CrossMessage> m) {
    std::lock_guard lock(mu);
    const auto it = ends.find(id);
    if (it == ends.end()) return;
    if (it->second.transit) {
        if (it->second.pending.size() < 10'000) it->second.pending.push_back(std::move(m));
    } else if (const std::shared_ptr<Inbox> to = it->second.owner.lock()) {
        to->post([id, m = std::move(m)](Impl& s) { arrive(s, id, m); });
    }
}

// Ends put in a message: no engine's, until it arrives.
void PageScript::Impl::PortHub::release(const std::vector<uint64_t>& ids, const std::shared_ptr<Inbox>& by, CrossMessage& m) {
    std::lock_guard lock(mu);
    for (const uint64_t id : ids) {
        m.ports.push_back(id);   // (each in its place, though it's not one to send)
        if (!owns(id, by)) continue;
        End& e = ends[id];
        e.transit = &m;
        e.owner.reset();
    }
}

// The ends in a message that has arrived: that engine's. What waited for them comes
// after it (by its inbox), when the script has the ports.
void PageScript::Impl::PortHub::claim(const CrossMessage& m, const std::shared_ptr<Inbox>& by) {
    std::lock_guard lock(mu);
    for (const uint64_t id : m.ports) {
        const auto it = ends.find(id);
        if (it == ends.end() || it->second.transit != &m) continue;
        it->second.transit = nullptr;
        it->second.owner = by;
        auto waited = std::move(it->second.pending);
        it->second.pending.clear();
        for (auto& w : waited) by->post([id, w = std::move(w)](Impl& s) { arrive(s, id, w); });
    }
}

void PageScript::Impl::PortHub::close(uint64_t id) {
    std::lock_guard lock(mu);
    auto end = ends.extract(id);   // (out of the map before it goes: its messages may close others)
    if (end.empty()) return;
    if (const auto peer = ends.find(end.mapped().peer); peer != ends.end()) peer->second.peer = 0;
}

void PageScript::Impl::PortHub::arrive(Impl& s, uint64_t id, const std::shared_ptr<const CrossMessage>& m) {
    PortHub& hub = get();
    if (!hub.owns(id, s.inbox)) {
        hub.deliver(id, m);   // sent on since: after it
        return;
    }
    hub.claim(*m, s.inbox);
    s.callGlobal(u"__xwebPortMessage", {Value::number(static_cast<double>(id)), wireTo(s.rt, m->items), idsTo(s.rt, m->ports)});
}

CrossMessage::~CrossMessage() {
    if (!ports.empty()) PageScript::dropPorts(*this);
}

void PageScript::dropPorts(const CrossMessage& m) {
    Impl::PortHub& hub = Impl::PortHub::get();
    std::lock_guard lock(hub.mu);
    for (const uint64_t id : m.ports)
        if (const auto it = hub.ends.find(id); it != hub.ends.end() && it->second.transit == &m) hub.close(id);
}

void PageScript::receiveMessage(std::shared_ptr<const CrossMessage> message, const std::string& origin, const Node* from_frame) {
    Impl& s = *impl_;
    if (!message) return;
    Impl::PortHub::get().claim(*message, s.inbox);
    s.task([&] {
        s.callGlobal(u"__xwebFrameMessage", {wireTo(s.rt, message->items), Value::string(js::utf16(origin)), from_frame ? s.wrap(from_frame) : Value::null(),
                                             idsTo(s.rt, message->ports)});
    });
    s.drainMicrotasks();
}

void PageScript::receiveSiblingMessage(std::shared_ptr<const CrossMessage> message, const std::string& origin, const std::string& from_name) {
    Impl& s = *impl_;
    if (!message) return;
    Impl::PortHub::get().claim(*message, s.inbox);
    s.task([&] {
        s.callGlobal(u"__xwebFrameMessage", {wireTo(s.rt, message->items), Value::string(js::utf16(origin)), Value::null(),
                                             idsTo(s.rt, message->ports), Value::string(js::utf16(from_name))});
    });
    s.drainMicrotasks();
}

// A page's message, to its worker: the ports in it the worker's from then on.
void PageScript::Impl::toWorker(Inbox& to, std::shared_ptr<const CrossMessage> m) {
    to.post([m = std::move(m)](Impl& s) {
        if (s.worker_loading) {
            s.worker_waiting.push_back(m);
            return;
        }
        PortHub::get().claim(*m, s.inbox);
        s.callGlobal(u"__xwebWorkerReceive", {wireTo(s.rt, m->items), idsTo(s.rt, m->ports)});
    });
}

// The page's side: new Worker() starts one; its messages go to its inbox. And a frame's
// window's postMessage, either way.
void PageScript::Impl::installWorkers() {
    Impl* self = this;
    if (host.framed) rt.put(rt.global(), u"__xwebFramed", Value::boolean(true));
    // __xwebFrameScope(document, window, iframe, events): a blank frame's document and its
    // window, the global its scripts run with. (They never do, if it's sandboxed when made.)
    method(rt.global(), u"__xwebFrameScope", 4, [self](Runtime&, const Value&, Args a) {
        Node* d = self->node(arg(a, 0));
        if (!d || d->type != NodeType::Document || !arg(a, 1).isObject() || !arg(a, 3).isObject() || self->frame_scopes.size() >= 256) return Value::undefined();
        const Node* iframe = arg(a, 2).isObject() ? self->thisElement(arg(a, 2)) : nullptr;
        if (!iframe) return Value::undefined();
        self->frame_scopes[d] = {arg(a, 1).asObject(), arg(a, 3).asObject(), iframe, sandboxRuns(iframe)};
        return Value::undefined();
    });
    // MessagePorts with an end in another engine (PortHub): __xwebPortPair() makes two
    // ends; __xwebPortPost(id, wire, ports) posts from one, to its peer;
    // __xwebPortKeep(id, wire, ports) puts a message that had come to one back, to go
    // with it where it's sent; __xwebPortClose(id).
    method(rt.global(), u"__xwebPortPair", 0, [self](Runtime& rt, const Value&, Args) {
        const auto [a, b] = PortHub::get().pair(self->inbox);
        return idsTo(rt, {a, b});
    });
    for (const bool keep : {false, true})
        method(rt.global(), keep ? u"__xwebPortKeep" : u"__xwebPortPost", 3, [self, keep](Runtime& rt, const Value&, Args a) {
            const uint64_t id = idFrom(arg(a, 0));
            PortHub& hub = PortHub::get();
            if (!hub.owns(id, self->inbox)) return Value::undefined();
            std::optional<Wire> w = wireFrom(rt, arg(a, 1));
            if (!w) rt.throwError("TypeError", "a message that couldn't be sent");
            const std::vector<uint64_t> ids = idsFrom(rt, arg(a, 2));
            auto m = std::make_shared<CrossMessage>();
            m->items = std::move(*w);
            std::lock_guard lock(hub.mu);
            const auto it = hub.ends.find(id);
            if (it == hub.ends.end()) return Value::undefined();
            hub.release(ids, self->inbox, *m);
            if (!keep) hub.deliver(it->second.peer, std::move(m));
            else if (it->second.pending.size() < 10'000) it->second.pending.push_back(std::move(m));
            return Value::undefined();
        });
    method(rt.global(), u"__xwebPortClose", 1, [self](Runtime&, const Value&, Args a) {
        if (PortHub::get().owns(idFrom(arg(a, 0)), self->inbox)) PortHub::get().close(idFrom(arg(a, 0)));
        return Value::undefined();
    });
    // __xwebFramePost(iframe, wire, targetOrigin, ports): to a frame of this page.
    method(rt.global(), u"__xwebFramePost", 4, [self](Runtime& rt, const Value&, Args a) {
        if (!self->host.post_to_frame || !arg(a, 0).isObject()) return Value::undefined();
        const Node* frame = self->thisElement(arg(a, 0));
        std::optional<Wire> w = wireFrom(rt, arg(a, 1));
        if (!w) rt.throwError("TypeError", "a message that couldn't be sent");
        auto m = std::make_shared<CrossMessage>();
        m->items = std::move(*w);
        PortHub::get().release(idsFrom(rt, arg(a, 3)), self->inbox, *m);
        self->host.post_to_frame(frame, std::move(m), js::utf8(rt.toStringValue(arg(a, 2))));
        return Value::undefined();
    });
    // __xwebParentPost(wire, targetOrigin, toTop): from this frame to its page (or, toTop,
    // to the page at the top, when that's another).
    method(rt.global(), u"__xwebParentPost", 4, [self](Runtime& rt, const Value&, Args a) {
        const bool to_top = rt.toBoolean(arg(a, 2));
        const auto& post = to_top ? self->host.post_to_top : self->host.post_to_parent;
        if (!post) return Value::undefined();
        std::optional<Wire> w = wireFrom(rt, arg(a, 0));
        if (!w) rt.throwError("TypeError", "a message that couldn't be sent");
        auto m = std::make_shared<CrossMessage>();
        m->items = std::move(*w);
        PortHub::get().release(idsFrom(rt, arg(a, 3)), self->inbox, *m);
        post(std::move(m), js::utf8(rt.toStringValue(arg(a, 1))));
        return Value::undefined();
    });
    // __xwebSiblingNames(): the names of the other frames of this frame's page.
    method(rt.global(), u"__xwebSiblingNames", 0, [self](Runtime& rt, const Value&, Args) {
        std::vector<Value> out;
        if (self->host.sibling_names)
            for (const std::string& n : self->host.sibling_names()) out.push_back(Value::string(js::utf16(n)));
        return Value::object(rt.newArray(std::move(out)));
    });
    // __xwebSiblingPost(name, wire, targetOrigin, ports): to the other frame of this
    // frame's page by that name.
    method(rt.global(), u"__xwebSiblingPost", 4, [self](Runtime& rt, const Value&, Args a) {
        if (!self->host.post_to_sibling) return Value::undefined();
        std::optional<Wire> w = wireFrom(rt, arg(a, 1));
        if (!w) rt.throwError("TypeError", "a message that couldn't be sent");
        auto m = std::make_shared<CrossMessage>();
        m->items = std::move(*w);
        PortHub::get().release(idsFrom(rt, arg(a, 3)), self->inbox, *m);
        self->host.post_to_sibling(js::utf8(rt.toStringValue(arg(a, 0))), std::move(m), js::utf8(rt.toStringValue(arg(a, 2))));
        return Value::undefined();
    });
    // __xwebWorkerStart(id, url, source, name, module)
    method(rt.global(), u"__xwebWorkerStart", 5, [self](Runtime& rt, const Value&, Args a) {
        const int id = static_cast<int>(rt.toNumber(arg(a, 0)));
        if (self->workers.size() >= 64) rt.throwError("Error", "too many workers");
        auto w = std::make_unique<WorkerThread>();
        w->inbox = std::make_shared<Inbox>();
        // (Where the system can't make a thread just then, the page is told, not ended.)
        try {
            w->thread = std::thread(&Impl::runWorker, self->inbox, w->inbox, id, js::utf8(rt.toStringValue(arg(a, 1))),
                                    js::utf8(rt.toStringValue(arg(a, 2))), js::utf8(rt.toStringValue(arg(a, 3))), rt.toBoolean(arg(a, 4)));
        } catch (const std::system_error&) {
            rt.throwError("Error", "the worker couldn't be started");
        }
        if (auto early = self->worker_early.extract(id))
            for (auto& m : early.mapped()) toWorker(*w->inbox, std::move(m));
        self->workers[id] = std::move(w);
        return Value::undefined();
    });
    // __xwebWorkerPost(id, wire, transfer, ports): to the worker; before it's started (its
    // script is on its way), kept for when it is.
    method(rt.global(), u"__xwebWorkerPost", 4, [self](Runtime& rt, const Value&, Args a) {
        const int id = static_cast<int>(rt.toNumber(arg(a, 0)));
        std::optional<Wire> w = wireFrom(rt, arg(a, 1));
        if (!w) rt.throwError("TypeError", "a message that couldn't be sent");
        auto m = std::make_shared<CrossMessage>();
        m->items = std::move(*w);
        PortHub::get().release(idsFrom(rt, arg(a, 3)), self->inbox, *m);
        if (const auto it = self->workers.find(id); it != self->workers.end()) toWorker(*it->second->inbox, std::move(m));
        else if (auto& early = self->worker_early[id]; early.size() < 10'000) early.push_back(std::move(m));
        detachAll(rt, arg(a, 2));
        return Value::undefined();
    });
    // __xwebWorkerStop(id): terminate(), or its script never came.
    method(rt.global(), u"__xwebWorkerStop", 1, [self](Runtime& rt, const Value&, Args a) {
        const int id = static_cast<int>(rt.toNumber(arg(a, 0)));
        self->worker_early.erase(id);
        self->workers.erase(id);
        return Value::undefined();
    });
}

}  // namespace fbx::xweb
