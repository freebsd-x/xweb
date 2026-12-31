// Web Audio's native side: __xwebAudio(what, graph, ...), what the page's classes
// (script_audio.h) ask of the graph that makes the sound (web_audio.h).

#include "script_impl.h"

#include <cstring>

#include "script_audio.h"
#include "xweb/web_audio.h"

namespace fbx::xweb {
namespace {

struct Playing {
    // (The stream first gone: its thread asks the graph.)
    std::shared_ptr<AudioGraph> graph;
    std::shared_ptr<PageScript::Host::AudioOut> out;
    std::vector<std::vector<float>> rendered;
};
struct Sounds {
    std::map<int, Playing> graphs;
    int next = 1;
    Object* listener = nullptr;   // what's told of a graph's news (Impl::audio_listener keeps it)
    // Samples given before, by where they are in the page's memory: a sound played again and
    // again isn't copied each time.
    std::map<const uint8_t*, std::weak_ptr<const SoundSamples>> given;
    // The files decoded for the page, as long as it keeps them.
    std::vector<std::weak_ptr<js::BufferData>> decoded;
    size_t waiting = 0;   // the bytes of those given and not decoded yet
    size_t decodedBytes() {
        size_t all = 0;
        std::erase_if(decoded, [&](const auto& d) {
            const auto b = d.lock();
            if (b) all += b->bytes.size();
            return !b || b->bytes.empty();
        });
        return all;
    }
};
// All of a page's decoded files together (they're twice that at most: once more as they play).
constexpr size_t kMostDecoded = 512u << 20;
// ... and of files given to be decoded that haven't been yet.
constexpr size_t kMostWaiting = 256u << 20;

constexpr size_t kMostGraphs = 64, kMostHeard = 12;

}  // namespace

void PageScript::Impl::installAudio() {
    if (host.worker) return;
    auto sounds = std::make_shared<Sounds>();
    Impl* self = this;
    Object* call = rt.newFunction(u"", 0, [self, sounds](Runtime& rt, const Value&, Args a) -> Value {
        const std::string what = js::utf8(rt.toStringValue(arg(a, 0)));
        const auto num = [&](size_t i) { return arg(a, i).isUndefined() ? 0.0 : rt.toNumber(arg(a, i)); };
        const auto whole = [&](size_t i) { const double v = num(i); return std::isfinite(v) ? static_cast<int>(std::clamp(v, -1e9, 1e9)) : 0; };
        const auto yes = [&](size_t i) { return rt.toBoolean(arg(a, i)); };
        // The numbers in a typed array, in place.
        const auto numbers = [&]<typename T>(const Value& v, T) {
            std::span<uint8_t> bytes;
            if (!rt.bufferSpan(v, bytes)) return std::span<T>{};
            return std::span<T>(reinterpret_cast<T*>(bytes.data()), bytes.size() / sizeof(T));
        };
        const auto list = [&](const Value& v, auto&& each) {
            const auto n = static_cast<size_t>(std::clamp(rt.toNumber(rt.get(v, u"length")), 0.0, 32.0));
            for (size_t i = 0; i < n; ++i) each(rt.get(v, PropertyKey(js::utf16(std::to_string(i)))));
        };
        const auto channels = [&](const Value& v) {
            std::vector<std::vector<float>> out;
            list(v, [&](const Value& c) { const auto s = numbers(c, 0.0f); out.emplace_back(s.begin(), s.end()); });
            return out;
        };
        const auto arrays = [&](const std::vector<std::vector<float>>& from) {
            std::vector<Value> out;
            for (const auto& c : from) out.push_back(Value::object(rt.newArrayBuffer({reinterpret_cast<const char*>(c.data()), c.size() * sizeof(float)})));
            return Value::object(rt.newArray(std::move(out)));
        };

        if (what == "graph") {
            if (sounds->graphs.size() >= kMostGraphs) rt.throwError("RangeError", "too many audio contexts");
            const int id = sounds->next++;
            auto graph = std::make_shared<AudioGraph>(num(1), whole(2));
            graph->notice = [box = std::weak_ptr<Inbox>(self->inbox), id, sounds = std::weak_ptr<Sounds>(sounds)] {
                const auto inbox = box.lock();
                if (!inbox) return;
                inbox->post([id, sounds](Impl& p) {
                    const auto s = sounds.lock();
                    if (s && s->listener) (void)p.rt.call(Value::object(s->listener), Value::undefined(), std::vector<Value>{Value::number(id)});
                });
            };
            sounds->graphs[id].graph = std::move(graph);
            return Value::number(id);
        }
        if (what == "listen") {
            sounds->listener = arg(a, 1).isObject() ? arg(a, 1).asObject() : nullptr;
            self->audio_listener = arg(a, 1);
            return Value::undefined();
        }
        const int id = whole(1);
        const auto it = sounds->graphs.find(id);
        if (it == sounds->graphs.end())   // (closed: its nodes do nothing, its time stands still)
            return what == "now" || what == "value" || what == "reduction" ? Value::number(0) : what == "node" ? Value::number(sounds->next++) : Value::undefined();
        Playing& p = it->second;
        AudioGraph& g = *p.graph;
        const int node = whole(2);

        // (By how often they're asked for.)
        if (what == "now") return Value::number(g.now());
        if (what == "change") {
            std::vector<float> curve;
            if (const auto c = numbers(arg(a, 8), 0.0f); !c.empty()) curve.assign(c.begin(), c.end());
            g.change(node, whole(3), static_cast<AudioGraph::Change>(std::clamp(whole(4), 0, 4)), num(5), num(6), num(7), std::move(curve));
        } else if (what == "value") {
            return Value::number(g.param(node, whole(3)));
        } else if (what == "set value") {
            g.setParam(node, whole(3), static_cast<float>(num(4)));
        } else if (what == "cancel") {
            g.cancel(node, whole(3), num(4), yes(5));
        } else if (what == "node") {
            const auto flat = numbers(arg(a, 4), 0.0f);
            std::vector<AudioGraph::ParamSpec> params;
            for (size_t i = 0; i + 2 < flat.size(); i += 3) params.push_back({flat[i], flat[i + 1], flat[i + 2]});
            return Value::number(g.add(static_cast<AudioGraph::Kind>(std::clamp(node, 1, 18)), params, whole(3)));
        } else if (what == "let go") {
            g.letGo(node);
        } else if (what == "connect") {
            g.connect(node, whole(3), whole(4), whole(5));
        } else if (what == "connect param") {
            g.connectParam(node, whole(3), whole(4), whole(5));
        } else if (what == "disconnect") {
            g.disconnect(node, whole(3), whole(4), whole(5), whole(6));
        } else if (what == "set") {
            g.set(node, js::utf8(rt.toStringValue(arg(a, 3))), num(4));
        } else if (what == "samples") {
            std::vector<std::span<float>> now;
            list(arg(a, 4), [&](const Value& c) { now.push_back(numbers(c, 0.0f)); });
            std::shared_ptr<const SoundSamples> samples;
            if (!now.empty() && !now[0].empty()) {
                const auto* key = reinterpret_cast<const uint8_t*>(now[0].data());
                if (const auto had = sounds->given.find(key); had != sounds->given.end()) samples = had->second.lock();
                const bool same = samples && samples->rate == static_cast<float>(num(3)) && samples->channels.size() == now.size() &&
                                  std::ranges::equal(samples->channels, now, [](const auto& x, const auto& y) { return x.size() == y.size() && std::memcmp(x.data(), y.data(), y.size_bytes()) == 0; });
                if (!same) {
                    auto made = std::make_shared<SoundSamples>();
                    made->rate = static_cast<float>(num(3));
                    for (const auto& c : now) made->channels.emplace_back(c.begin(), c.end()), made->channels.back().resize(now[0].size());
                    samples = std::move(made);
                    std::erase_if(sounds->given, [](const auto& e) { return e.second.expired(); });
                    sounds->given[key] = samples;
                }
            }
            g.setSamples(node, std::move(samples), !yes(5));
        } else if (what == "start") {
            g.start(node, num(3), num(4), num(5));
        } else if (what == "stop") {
            g.stop(node, num(3));
        } else if (what == "wave") {
            g.setWave(node, numbers(arg(a, 3), 0.0f), numbers(arg(a, 4), 0.0f), yes(5));
        } else if (what == "curve") {
            const auto c = numbers(arg(a, 3), 0.0f);
            g.setCurve(node, {c.begin(), c.end()});
        } else if (what == "filter") {
            const auto f = numbers(arg(a, 3), 0.0), b = numbers(arg(a, 4), 0.0);
            g.setFilter(node, {f.begin(), f.end()}, {b.begin(), b.end()});
        } else if (what == "response") {
            g.response(node, numbers(arg(a, 3), 0.0f), numbers(arg(a, 4), 0.0f), numbers(arg(a, 5), 0.0f));
        } else if (what == "look") {
            const auto kind = static_cast<AudioGraph::Look>(std::clamp(whole(3), 0, 3));
            const bool floats = kind == AudioGraph::Look::FloatTime || kind == AudioGraph::Look::FloatFrequency;
            g.look(node, kind, floats ? std::span<uint8_t>{} : numbers(arg(a, 4), uint8_t{}), floats ? numbers(arg(a, 4), 0.0f) : std::span<float>{});
        } else if (what == "reduction") {
            return Value::number(g.reduction(node));
        } else if (what == "ended") {
            std::vector<Value> out;
            for (const int n : g.ended()) out.push_back(Value::number(n));
            return Value::object(rt.newArray(std::move(out)));
        } else if (what == "blocks") {
            std::vector<Value> out;
            for (const AudioGraph::Block& b : g.blocks()) out.push_back(Value::object(rt.newArray({Value::number(b.node), Value::number(b.at), arrays(b.input)})));
            return Value::object(rt.newArray(std::move(out)));
        } else if (what == "answer") {
            g.answer(node, channels(arg(a, 3)));
        } else if (what == "run") {
            // Heard from now on, or not. False: the browser won't have it yet.
            if (!yes(2)) {
                if (p.out) p.out->pause(true);
                return Value::boolean(true);
            }
            if (p.out) return p.out->pause(false), Value::boolean(true);
            if (!self->host.audio_out || std::ranges::count_if(sounds->graphs, [](const auto& e) { return e.second.out != nullptr; }) >= static_cast<ptrdiff_t>(kMostHeard)) return Value::boolean(false);
            p.out = self->host.audio_out([graph = p.graph](int16_t* stereo, size_t frames, int rate) { graph->fill(stereo, frames, rate); });
            return Value::boolean(p.out != nullptr);
        } else if (what == "close") {
            p.out.reset();   // (its thread has ended)
            sounds->graphs.erase(it);
        } else if (what == "render") {
            // For some 8 ms; what's left to be.
            double left = num(2);
            const double until = self->now() + 8;
            do {
                const double some = std::min(left, 64.0 * AudioGraph::kQuantum);
                g.render(p.rendered, static_cast<size_t>(some));
                left -= some;
            } while (left > 0 && self->now() < until);
            return Value::number(left);
        } else if (what == "rendered") {
            const Value out = arrays(p.rendered);
            p.rendered.clear();
            return out;
        } else if (what == "decode") {
            std::string bytes;
            Object* promise = rt.newPromise();
            if (!rt.bufferBytes(arg(a, 2), bytes) || !self->host.decode_audio) return rt.resolvePromise(promise, Value::null()), Value::object(promise);
            if (sounds->waiting + bytes.size() > kMostWaiting) {
                if (self->host.console) self->host.console("warn", "A sound file wasn't decoded: this page has too many waiting already.");
                return rt.resolvePromise(promise, Value::null()), Value::object(promise);
            }
            const size_t size = bytes.size();
            sounds->waiting += size;
            rt.detachArrayBuffer(arg(a, 2));
            self->pending_fetches.push_back(promise);
            self->host.decode_audio(std::move(bytes), static_cast<int>(g.rate()), [self, promise, sounds, size, alive = std::weak_ptr<bool>(self->alive)](std::optional<std::vector<std::vector<float>>> got) {
                if (alive.expired()) return;
                sounds->waiting -= std::min(sounds->waiting, size);
                if (got) {
                    size_t more = 0;
                    for (const auto& c : *got) more += c.size() * sizeof(float);
                    if (sounds->decodedBytes() + more > kMostDecoded) self->rt.collectGarbage();   // (what it has let go of)
                    if (sounds->decodedBytes() + more > kMostDecoded) {
                        got.reset();
                        if (self->host.console) self->host.console("warn", "A sound file wasn't decoded: this page keeps too many already.");
                    }
                }
                const auto kept = [&](const std::vector<std::vector<float>>& from) {
                    std::vector<Value> out;
                    for (const auto& c : from) {
                        Object* b = self->rt.newArrayBuffer({reinterpret_cast<const char*>(c.data()), c.size() * sizeof(float)});
                        sounds->decoded.push_back(b->rare().buffer);
                        out.push_back(Value::object(b));
                    }
                    return Value::object(self->rt.newArray(std::move(out)));
                };
                std::erase(self->pending_fetches, promise);
                self->task([&] { self->rt.resolvePromise(promise, got && !got->empty() && !got->front().empty() ? kept(*got) : Value::null()); });
                self->drainMicrotasks();
            });
            return Value::object(promise);
        }
        return Value::undefined();
    });
    Object* later = rt.newFunction(u"", 1, [self](Runtime& rt, const Value&, Args a) {
        if (!rt.isCallable(arg(a, 0))) rt.throwError("TypeError", "not a function");
        if (self->tasks.size() < kMaxTimers) self->tasks.push_back({arg(a, 0), self->now()});
        return Value::undefined();
    });

    // The names are there from the start; what they stand for is read in the first time one's
    // asked for (few pages do, and it'd take each page time).
    Object* g = rt.global();
    audio_parts = Value::object(rt.newArray({Value::object(call), Value::object(later)}));
    const auto read = [self](Runtime& rt) {
        if (self->audio_parts.isUndefined()) return;
        const Value parts = std::exchange(self->audio_parts, Value::undefined());
        self->audio_kept = parts;   // (while it's being read)
        const Runtime::Result made = rt.evaluate(kAudioPrelude, "prelude");
        if (!made.ok) return self->report("the Web Audio prelude failed: " + made.error);
        self->audio_kept = Value::object(rt.newArray({parts, made.value}));
        const Value all = rt.call(made.value, Value::undefined(), std::vector<Value>{rt.get(parts, u"0"), rt.get(parts, u"1")});
        self->audio_kept = all;
        for (const char16_t* name : kAudioNames) {
            js::Property* own = rt.global()->own(PropertyKey(name));
            if (!own || !(own->flags & js::kAccessor)) continue;   // (the page put its own there)
            js::Property p;
            p.value = rt.get(all, name);
            p.flags = js::kWritable | js::kConfigurable;
            rt.global()->define(PropertyKey(name), p);
        }
    };
    for (const char16_t* name : kAudioNames) {
        js::Property p;
        p.flags = js::kAccessor | js::kConfigurable;
        p.getter = rt.newFunction(u"get " + std::u16string(name), 0, [name, read, self](Runtime& rt, const Value&, Args) {
            read(rt);
            return self->audio_kept.isObject() ? rt.get(self->audio_kept, name) : Value::undefined();
        });
        p.setter = rt.newFunction(u"set " + std::u16string(name), 1, [name](Runtime& rt, const Value&, Args a) {
            js::Property own;
            own.value = arg(a, 0);
            own.flags = js::kWritable | js::kConfigurable;
            rt.global()->define(PropertyKey(name), own);
            return Value::undefined();
        });
        g->define(PropertyKey(name), p);
    }
}

}  // namespace fbx::xweb
