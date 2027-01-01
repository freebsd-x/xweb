// The Fetch Standard's part the browser keeps for itself, out of the page's reach: which
// headers a page may send, whether cookies go, the referrer, and CORS (preflights, which
// responses a page may read, and which of their headers). The page's fetch() and
// XMLHttpRequest (script_prelude.cc) come here through __xwebFetch; the viewer below
// only carries requests (and keeps pages on the web away from this machine).

#include "script_impl.h"
#include "idb_store.h"

namespace fbx::xweb {

namespace {

std::string lowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// scheme://host[:port], or "null" for what has no origin.
std::string originOf(const std::string& url) {
    const Url u = parseUrl(url);
    if ((u.scheme != "http" && u.scheme != "https") || !u.has_authority) return "null";
    std::string host = lowerAscii(u.authority);
    if (const size_t at = host.rfind('@'); at != std::string::npos) host = host.substr(at + 1);
    if (u.scheme == "http" && host.ends_with(":80")) host.resize(host.size() - 3);
    if (u.scheme == "https" && host.ends_with(":443")) host.resize(host.size() - 4);
    return u.scheme + "://" + host;
}

bool forbiddenRequestHeader(const std::string& name) {
    static const char* const kForbidden[] = {"accept-charset", "accept-encoding", "access-control-request-headers", "access-control-request-method",
                                             "connection", "content-length", "cookie", "cookie2", "date", "dnt", "expect", "host", "keep-alive",
                                             "origin", "referer", "set-cookie", "te", "trailer", "transfer-encoding", "upgrade", "via"};
    for (const char* f : kForbidden)
        if (name == f) return true;
    return name.starts_with("proxy-") || name.starts_with("sec-");
}

// A request header CORS lets through without asking first.
bool safelistedRequestHeader(const std::string& name, const std::string& value) {
    if (value.size() > 128) return false;
    if (name == "accept" || name == "accept-language" || name == "content-language") return true;
    if (name == "content-type") {
        std::string type = lowerAscii(value.substr(0, value.find(';')));
        while (!type.empty() && type.back() == ' ') type.pop_back();
        return type == "application/x-www-form-urlencoded" || type == "multipart/form-data" || type == "text/plain";
    }
    return false;
}

bool safelistedResponseHeader(const std::string& name) {
    for (const char* h : {"cache-control", "content-language", "content-length", "content-type", "expires", "last-modified", "pragma"})
        if (name == h) return true;
    return false;
}

std::string headerValue(const std::vector<std::pair<std::string, std::string>>& headers, const std::string& name) {
    std::string out;
    for (const auto& [k, v] : headers)
        if (k == name) out += (out.empty() ? "" : ", ") + v;
    return out;
}

std::vector<std::string> tokens(const std::string& list) {
    std::vector<std::string> out;
    size_t at = 0;
    while (at <= list.size()) {
        size_t end = list.find(',', at);
        if (end == std::string::npos) end = list.size();
        std::string t = list.substr(at, end - at);
        while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.erase(t.begin());
        while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.pop_back();
        if (!t.empty()) out.push_back(lowerAscii(t));
        at = end + 1;
    }
    return out;
}

// What a CORS check says about a response: allowed, or why not.
std::string corsCheck(const PageScript::Host::Response& r, const std::string& origin, bool credentials) {
    const std::string acao = headerValue(r.headers, "access-control-allow-origin");
    if (acao.empty()) return "the server doesn't allow this page to read its response (no Access-Control-Allow-Origin)";
    if (acao == "*") {
        if (credentials) return "a credentialed request can't be answered with Access-Control-Allow-Origin: *";
    } else if (acao != origin) {
        return "Access-Control-Allow-Origin is " + acao + ", not " + origin;
    }
    if (credentials && headerValue(r.headers, "access-control-allow-credentials") != "true")
        return "the server doesn't allow credentials (Access-Control-Allow-Credentials)";
    return {};
}

}  // namespace

std::string script_detail::siteOf(const std::string& url) { return originOf(url); }

// __xwebFetch(url, method, headers [[name, value]...], body, mode, credentials, sync) → a
// promise of [status, url, contentType, ArrayBuffer, [[name, value]...], type], rejected
// with a TypeError when there's no response the page may have. With `sync` (and a host that
// can wait), the array itself once the response is in, or a TypeError thrown.
// (A worker's go by way of its page, which knows where they're kept: script_worker.cc.)
void PageScript::Impl::askIdbStore(const std::string& request, std::function<void(std::optional<std::string>)> done) {
    const auto memory = [this](const std::string& what) {
        static std::map<std::string, IdbMemory> stores;   // by origin, for this run (pages' thread's)
        return stores[originOf(host.url)].ask(what);
    };
    if (!host.idb || idb == Idb::Memory) return done(host.worker ? std::nullopt : memory(request));
    host.idb(host.url, request, [this, alive = std::weak_ptr<bool>(this->alive), done = std::move(done), memory, request](std::optional<std::string> got) {
        if (alive.expired()) return;
        // Not to be had here from the start (a frame of another site): in memory instead, as
        // its localStorage is. Once it's been had, what fails has failed.
        if (got) idb = Idb::Kept;
        else if (idb != Idb::Kept && !host.worker) idb = Idb::Memory, got = memory(request);
        done(std::move(got));
    });
}

Value PageScript::Impl::askIdb(Args a) {
    std::string request;
    if (!rt.bufferBytes(arg(a, 0), request)) rt.throwError("TypeError", "not a request");
    Object* promise = rt.newPromise();
    pending_fetches.push_back(promise);
    auto now = std::make_shared<bool>(true);   // answered before this returns: nothing to run after
    askIdbStore(request, [this, promise, now](std::optional<std::string> got) {
        const auto answer = [&] { rt.resolvePromise(promise, got ? Value::object(rt.newArrayBuffer(*got)) : Value::null()); };
        std::erase(pending_fetches, promise);
        if (*now) return answer();
        rt.setStepBudget(kTaskBudget);
        task(answer);
        drainMicrotasks();
    });
    *now = false;
    return Value::object(promise);
}

Value PageScript::Impl::browserFetch(Args a) {
    Object* promise = rt.newPromise();
    const auto refuse = [&](const std::string& why) {
        if (arg(a, 6).isBoolean() && arg(a, 6).asBoolean() && host.fetch_sync) rt.throwError("TypeError", "Failed to fetch: " + why);
        rt.rejectPromise(promise, Value::object(rt.newError("TypeError", "Failed to fetch: " + why)));
        return Value::object(promise);
    };
    auto req = std::make_shared<Host::Request>();
    req->url = resolveUrl(host.base, js::utf8(rt.toStringValue(arg(a, 0))));
    if (const size_t hash = req->url.find('#'); hash != std::string::npos) req->url.resize(hash);
    req->method = arg(a, 1).isUndefined() ? "GET" : upper(js::utf8(rt.toStringValue(arg(a, 1))));
    const std::string mode = arg(a, 4).isUndefined() ? "cors" : js::utf8(rt.toStringValue(arg(a, 4)));
    const std::string credentials = arg(a, 5).isUndefined() ? "same-origin" : js::utf8(rt.toStringValue(arg(a, 5)));
    // The page's headers, without those only the browser sets.
    std::vector<std::pair<std::string, std::string>> page_headers;
    if (arg(a, 2).isObject()) {
        for (const Value& pair : rt.iterateToList(arg(a, 2))) {
            if (!pair.isObject()) continue;
            const std::string name = lowerAscii(js::utf8(rt.toStringValue(rt.get(pair, u"0"))));
            const std::string value = js::utf8(rt.toStringValue(rt.get(pair, u"1")));
            if (name.empty() || name.find_first_of("\r\n:") != std::string::npos || value.find_first_of("\r\n") != std::string::npos) continue;
            if (forbiddenRequestHeader(name)) continue;
            page_headers.emplace_back(name, value);
        }
    }
    if (arg(a, 3).isString()) req->body = js::utf8(arg(a, 3).asString());
    else if (!arg(a, 3).isNullish() && !rt.bufferBytes(arg(a, 3), req->body)) req->body = js::utf8(rt.toStringValue(arg(a, 3)));
    req->content_type = headerValue(page_headers, "content-type");
    if (!host.fetch) return refuse("no network here");
    const Url target = parseUrl(req->url);
    if (target.scheme != "http" && target.scheme != "https") return refuse("only http and https can be fetched");

    const std::string origin = originOf(host.url);
    const bool same = originOf(req->url) == origin;
    if (mode == "same-origin" && !same) return refuse("a same-origin request to another origin");
    const bool opaque = mode == "no-cors" && !same;
    if (opaque) {
        if (req->method != "GET" && req->method != "HEAD" && req->method != "POST") return refuse("no-cors allows only GET, HEAD and POST");
        std::erase_if(page_headers, [](const auto& h) { return !safelistedRequestHeader(h.first, h.second); });
    }
    req->cookies = credentials == "include" || (credentials == "same-origin" && same);
    req->headers = page_headers;
    // Origin for what crosses origins or changes things; the referrer as
    // strict-origin-when-cross-origin has it.
    if (!same || (req->method != "GET" && req->method != "HEAD")) req->headers.emplace_back("Origin", origin);
    {
        const Url page = parseUrl(host.url);
        const bool downgrade = page.scheme == "https" && target.scheme == "http";
        if (!downgrade && (page.scheme == "http" || page.scheme == "https"))
            req->headers.emplace_back("Referer", same ? parseUrl(host.url).withoutFragment() : origin + "/");
    }
    const bool simple = (req->method == "GET" || req->method == "HEAD" || req->method == "POST") &&
                        std::all_of(page_headers.begin(), page_headers.end(), [](const auto& h) { return safelistedRequestHeader(h.first, h.second); });
    const bool with_credentials = credentials == "include";

    std::weak_ptr<bool> alive = this->alive;
    Impl* self = this;
    // Its body as it arrives, given to the prelude's function (its 8th argument: a chunk or
    // null, whether that's the end, and why if it stopped short): fetch()'s, where the
    // browser can, and the page may read the body.
    const bool sync_asked = arg(a, 6).isBoolean() && arg(a, 6).asBoolean() && host.fetch_sync;
    const Value sink = arg(a, 7);
    const bool streamed = host.fetch_pieces && rt.isCallable(sink) && !opaque && !sync_asked;
    // (Set once the page was refused the answer: what comes of it after goes nowhere.)
    auto dropped = std::make_shared<bool>(false);
    // What the page gets of a response: its parts, or (`why` said) nothing.
    auto shape = [self, origin, same, opaque, with_credentials, streamed](Host::Response r, std::string& why) -> Value {
            Runtime& rt = self->rt;
            const auto fail = [&](const std::string& w) {
                why = w.empty() ? "failed" : w;
                return Value::undefined();
            };
            if (!r.ok) return fail(r.error);
            // A same-origin request that ended up elsewhere is a cross-origin response.
            const bool cross = !same || originOf(r.url) != origin;
            std::string type = cross ? "cors" : "basic";
            std::vector<std::pair<std::string, std::string>> shown;
            if (opaque) {
                type = "opaque";
                r.status = 0;
                r.body.clear();
                r.content_type.clear();
                r.url.clear();
            } else if (cross) {
                if (const std::string no = corsCheck(r, origin, with_credentials); !no.empty()) {
                    self->report("CORS: " + no + " (" + r.url + ")");
                    return fail("CORS");
                }
                const std::vector<std::string> exposed = tokens(headerValue(r.headers, "access-control-expose-headers"));
                const bool all = !with_credentials && std::find(exposed.begin(), exposed.end(), "*") != exposed.end();
                for (const auto& h : r.headers)
                    if (all || safelistedResponseHeader(h.first) || std::find(exposed.begin(), exposed.end(), h.first) != exposed.end()) shown.push_back(h);
            } else {
                shown = r.headers;
            }
            std::vector<Value> header_values;
            for (const auto& [k, v] : shown) header_values.push_back(Value::object(rt.newArray({str(k), str(v)})));
            Object* parts = rt.newArray({Value::number(r.status), str(r.url), str(r.content_type), Value::object(rt.newArrayBuffer(r.body)),
                                         Value::object(rt.newArray(std::move(header_values))), str(type), Value::boolean(streamed)});
            return Value::object(parts);
    };
    // A synchronous request: the response waited for here, then given back at once.
    const bool sync = arg(a, 6).isBoolean() && arg(a, 6).asBoolean() && host.fetch_sync;
    auto waited = std::make_shared<std::optional<Host::Response>>();
    std::function<void(Host::Response)> finish;
    if (sync) {
        finish = [waited](Host::Response r) { *waited = std::move(r); };
    } else {
        pending_fetches.push_back(promise);
        // Settle the page's promise from a response the page may have (or not).
        finish = [self, alive, promise, shape, dropped](Host::Response r) {
            if (alive.expired()) return;
            self->net_cookie.reset();   // its Set-Cookie may have changed document.cookie
            auto& pend = self->pending_fetches;
            pend.erase(std::remove(pend.begin(), pend.end(), promise), pend.end());
            self->rt.setStepBudget(kTaskBudget);
            self->task([&] {
                std::string why;
                const Value parts = shape(std::move(r), why);
                if (!why.empty()) self->rt.rejectPromise(promise, Value::object(self->rt.newError("TypeError", "Failed to fetch: " + why)));
                else self->rt.resolvePromise(promise, parts);
                if (!why.empty()) *dropped = true;
            });
            self->drainMicrotasks();
            self->dirty.set = true;   // (what its handlers changed, they've said)
        };
    }
    if (streamed) fetch_sinks.push_back(sink);
    const auto forget = [self, sink] {
        const auto it = std::find_if(self->fetch_sinks.begin(), self->fetch_sinks.end(), [&](const Value& v) { return v.isObject() && v.asObject() == sink.asObject(); });
        if (it != self->fetch_sinks.end()) self->fetch_sinks.erase(it);
    };
    // The request itself (a preflight before it goes the usual way, whole).
    const auto send_it = [self, alive, streamed, sink, dropped, forget](const Host::Request& rq, const std::function<void(Host::Response)>& done,
                                                                        const std::function<void(const Host::Request&, std::function<void(Host::Response)>)>& whole) {
        if (!streamed) return whole(rq, done);
        self->host.fetch_pieces(rq, [alive, done, dropped, forget](Host::Response r) {
            if (alive.expired()) return;
            const bool ok = r.ok;
            done(std::move(r));
            if (!ok || *dropped) forget();
            if (!ok) *dropped = true;   // (nothing follows it anyway)
        }, [self, alive, sink, dropped, forget](std::string piece, bool end, std::string error) -> bool {
            if (alive.expired() || *dropped) return false;
            bool enough = false;   // (the prelude's function says so: aborted, or its stream cancelled)
            self->rt.setStepBudget(kTaskBudget);
            self->task([&] {
                const Value args[3] = {piece.empty() ? Value::null() : Value::object(self->rt.newArrayBuffer(piece)), Value::boolean(end),
                                       error.empty() ? Value::undefined() : str(error)};
                const Value said = self->rt.call(sink, Value::undefined(), std::span<const Value>(args, 3));
                enough = said.isBoolean() && said.asBoolean();
            });
            self->drainMicrotasks();
            self->dirty.set = true;
            if (end || enough) {
                *dropped = true;
                forget();
            }
            return !*dropped;
        });
    };
    const auto send = [self, sync](const Host::Request& rq, std::function<void(Host::Response)> done) {
        if (!sync) return self->host.fetch(rq, std::move(done));
        std::optional<Host::Response> r = self->host.fetch_sync(rq);
        if (!r) {
            r.emplace();
            r->error = "the request couldn't be sent";
        }
        done(std::move(*r));
    };
    const auto answer = [&]() -> Value {
        if (!sync) return Value::object(promise);
        net_cookie.reset();
        std::string why;
        Value parts = waited->has_value() ? shape(std::move(**waited), why) : Value::undefined();
        if (!waited->has_value()) why = "no response";
        if (!why.empty()) rt.throwError("TypeError", "Failed to fetch: " + why);
        return parts;
    };
    if (same || opaque || simple) {
        send_it(*req, finish, send);
        return answer();
    }
    // A preflight first: may this page send this method and these headers?
    Host::Request pre;
    pre.url = req->url;
    pre.method = "OPTIONS";
    pre.headers.emplace_back("Origin", origin);
    pre.headers.emplace_back("Access-Control-Request-Method", req->method);
    std::vector<std::string> asked;
    for (const auto& h : page_headers)
        if (!safelistedRequestHeader(h.first, h.second)) asked.push_back(h.first);
    std::sort(asked.begin(), asked.end());
    asked.erase(std::unique(asked.begin(), asked.end()), asked.end());
    if (!asked.empty()) {
        std::string list;
        for (const auto& n : asked) list += (list.empty() ? "" : ",") + n;
        pre.headers.emplace_back("Access-Control-Request-Headers", list);
    }
    send(pre, [self, alive, req, finish, send, send_it, forget, origin, with_credentials, asked](Host::Response r) {
        if (alive.expired()) return;
        std::string why;
        if (!r.ok) why = r.error.empty() ? "the preflight request failed" : r.error;
        else if (r.status < 200 || r.status >= 300) why = "the preflight was answered " + std::to_string(r.status);
        else why = corsCheck(r, origin, with_credentials);
        if (why.empty()) {
            const std::vector<std::string> methods = tokens(headerValue(r.headers, "access-control-allow-methods"));
            const bool any_method = !with_credentials && std::find(methods.begin(), methods.end(), "*") != methods.end();
            if (!any_method && std::find(methods.begin(), methods.end(), lowerAscii(req->method)) == methods.end() &&
                req->method != "GET" && req->method != "HEAD" && req->method != "POST")
                why = "the method " + req->method + " isn't allowed (Access-Control-Allow-Methods)";
        }
        if (why.empty()) {
            const std::vector<std::string> allowed = tokens(headerValue(r.headers, "access-control-allow-headers"));
            const bool any_header = !with_credentials && std::find(allowed.begin(), allowed.end(), "*") != allowed.end();
            for (const auto& n : asked)
                if (!any_header && std::find(allowed.begin(), allowed.end(), n) == allowed.end()) why = "the header " + n + " isn't allowed (Access-Control-Allow-Headers)";
        }
        if (!why.empty()) {
            Host::Response refused;
            refused.error = "CORS preflight: " + why;
            self->report("CORS: " + why + " (" + req->url + ")");
            forget();
            finish(refused);
            return;
        }
        send_it(*req, finish, send);
    });
    return answer();
}

// __xwebSocketOpen(url, protocols, onEvent) → the socket's id, or 0 if none can open here
// (the prelude then fails it, as a browser does a connection it can't make). The prelude
// has checked the address and protocols. onEvent gets ('open', protocol, extensions),
// ('message', binary, data: a string, or an ArrayBuffer) and, last, ('close', code,
// reason, clean).
Value PageScript::Impl::browserSocketOpen(Args a) {
    if (!host.web_socket || !rt.isCallable(arg(a, 2)) || sockets.size() >= 200) return Value::number(0);
    const std::string url = js::utf8(rt.toStringValue(arg(a, 0)));
    const std::string protocols = js::utf8(rt.toStringValue(arg(a, 1)));
    const int id = next_socket++;
    std::weak_ptr<bool> alive = this->alive;
    Impl* self = this;
    std::shared_ptr<Host::Socket> link = host.web_socket(url, originOf(host.url), protocols, [self, alive, id](Host::SocketEvent e) {
        if (!alive.expired()) self->socketEvent(id, std::move(e));
    });
    if (!link) return Value::number(0);
    sockets[id] = {std::move(link), arg(a, 2)};
    return Value::number(id);
}

// __xwebSocketSend(id, data): a string goes as text, an ArrayBuffer or a view as bytes.
Value PageScript::Impl::browserSocketSend(Args a) {
    const auto it = sockets.find(static_cast<int>(rt.toNumber(arg(a, 0))));
    if (it == sockets.end()) return Value::boolean(false);
    if (arg(a, 1).isString()) {
        it->second.link->send(false, js::utf8(arg(a, 1).asString()));
        return Value::boolean(true);
    }
    std::string bytes;
    if (!rt.bufferBytes(arg(a, 1), bytes)) return Value::boolean(false);
    it->second.link->send(true, std::move(bytes));
    return Value::boolean(true);
}

// __xwebSocketClose(id, code, reason): code 0 for none. Its 'close' event comes later.
Value PageScript::Impl::browserSocketClose(Args a) {
    const auto it = sockets.find(static_cast<int>(rt.toNumber(arg(a, 0))));
    if (it == sockets.end()) return Value::undefined();
    const double code = rt.toNumber(arg(a, 1));
    it->second.link->close(code >= 1000 && code <= 4999 ? static_cast<uint16_t>(code) : 0, js::utf8(rt.toStringValue(arg(a, 2))));
    return Value::undefined();
}

void PageScript::Impl::socketEvent(int id, Host::SocketEvent e) {
    const auto it = sockets.find(id);
    if (it == sockets.end()) return;
    const Value fn = it->second.on_event;   // (rooted while its entry is there: until after the call)
    rt.setStepBudget(kTaskBudget);
    task([&] {
        if (e.kind == Host::SocketEvent::Open) {
            const Value args[3] = {str("open"), str(e.data), str(e.extensions)};
            rt.call(fn, Value::undefined(), std::span<const Value>(args, 3));
        } else if (e.kind == Host::SocketEvent::Message) {
            const Value data = e.binary ? Value::object(rt.newArrayBuffer(e.data)) : str(e.data);
            const Value args[3] = {str("message"), Value::boolean(e.binary), data};
            rt.call(fn, Value::undefined(), std::span<const Value>(args, 3));
        } else {
            const Value args[4] = {str("close"), Value::number(e.code), str(e.data), Value::boolean(e.clean)};
            rt.call(fn, Value::undefined(), std::span<const Value>(args, 4));
        }
    });
    if (e.kind == Host::SocketEvent::Close) sockets.erase(id);
    drainMicrotasks();
    dirty.set = true;   // (what its handlers changed, they've said)
}

}  // namespace fbx::xweb
