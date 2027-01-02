// The interpreter: values, objects and the language's operations, and evaluation of
// the parser's tree, statement by statement and expression by expression.

#include <algorithm>
#include <chrono>
#include <charconv>
#include <array>
#include <cmath>
#include <map>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <unordered_set>

#include "ast.h"
#include "bigint.h"
#include "coroutine.h"
#include "internal.h"
#include "interpreter.h"
#include "xweb/js.h"

namespace fbx::xweb::js {


// ── Strings ───────────────────────────────────────────────────────────────────

std::u16string utf16(std::string_view s) {
    std::u16string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        char32_t cp;
        size_t n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 4; }
        else { out += u'�'; ++i; continue; }
        if (i + n > s.size()) { out += u'�'; break; }
        bool bad = false;
        for (size_t k = 1; k < n; ++k) {
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            if ((cc & 0xC0) != 0x80) { bad = true; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (bad) { out += u'�'; ++i; continue; }
        i += n;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out += static_cast<char16_t>(0xD800 + (cp >> 10));
            out += static_cast<char16_t>(0xDC00 + (cp & 0x3FF));
        } else {
            out += static_cast<char16_t>(cp);
        }
    }
    return out;
}

std::string utf8(std::u16string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        char32_t cp = s[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;   // a lone surrogate
        }
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) { out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else { out += static_cast<char>(0xF0 | (cp >> 18)); out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    }
    return out;
}

Value Value::string(std::u16string s) { return string(JSString::make(std::move(s))); }

size_t ValueHash::operator()(const Value& v) const noexcept {
    switch (v.type()) {
        case Value::Type::String: return std::hash<std::u16string>{}(v.asString());
        case Value::Type::Number: {
            const double d = v.asNumber();
            if (d == 0) return 0;               // +0 and -0 are the same key
            if (std::isnan(d)) return 1;
            return std::hash<double>{}(d);
        }
        case Value::Type::Boolean: return v.asBoolean() ? 3 : 2;
        case Value::Type::Object: return std::hash<const void*>{}(v.asObject());
        case Value::Type::BigInt: return std::hash<std::u16string>{}(v.bigintDigits()) ^ 0x5bd1e995;
        case Value::Type::Symbol: return std::hash<const void*>{}(v.asSymbol());
        default: return static_cast<size_t>(v.type()) + 7;
    }
}

bool ValueSameZero::operator()(const Value& a, const Value& b) const noexcept { return Runtime::sameValueZero(a, b); }

// A canonical array index ("0", "17"; not "01" or "4294967295"), or -1.
int64_t arrayIndex(const std::u16string& s) {
    if (s.empty() || s.size() > 10) return -1;
    if (s.size() > 1 && s[0] == u'0') return -1;
    uint64_t v = 0;
    for (char16_t c : s) {
        if (c < u'0' || c > u'9') return -1;
        v = v * 10 + (c - u'0');
    }
    return v < 4294967295ull ? static_cast<int64_t>(v) : -1;
}

std::u16string indexKey(uint64_t i) {
    std::u16string s;
    if (i == 0) return u"0";
    while (i) {
        s.insert(s.begin(), static_cast<char16_t>(u'0' + i % 10));
        i /= 10;
    }
    return s;
}

// ── Objects ───────────────────────────────────────────────────────────────────

Object::~Object() = default;
// Three cache lines, and the allocator's 192-byte class lays them out on line boundaries:
// a collection reads every live object's. What's rare goes in Object::Rare.
static_assert(sizeof(void*) != 8 || sizeof(Object) <= 192, "an Object outgrew three cache lines");

// The same literal's name again and again (a built-in's u"next"): kept, by where it is,
// and looked at too, in case something else is there now.
SharedName::SharedName(const char16_t* literal) {
    thread_local std::array<std::pair<const char16_t*, JSString>, 1024> kept;
    auto& [at, s] = kept[(reinterpret_cast<uintptr_t>(literal) >> 1) * 0x9E3779B97F4A7C15ull >> 54];
    if (at != literal || !s || *s != literal) {
        at = literal;
        s = JSString::make(std::u16string(literal));
    }
    if (!s->empty()) s_ = s;
}

size_t Object::keyHash(const PropertyKey& k) noexcept {
    if (k.hash) return k.hash;
    size_t h;
    if (k.symbol) {
        h = (reinterpret_cast<uintptr_t>(k.symbol) >> 4) * 0x9E3779B97F4A7C15ull;
    } else {
        h = 1469598103934665603ull;
        for (const char16_t c : k.name) h = (h ^ c) * 1099511628211ull;
    }
    k.hash = h;
    return h;
}

// ── Shapes ──

// (Why Shape::with last said no, for XWEB_LOOKUP_STATS: see Object::ownKeysNow.)
thread_local const char* t_shape_refused = nullptr;
thread_local size_t t_shapes_made = 0;

void Shape::Table::index() {
    size_t cap = 32;
    while (cap < keys.size() * 2) cap *= 2;
    idx.assign(cap, 0);
    for (uint32_t k = 0; k < keys.size(); ++k) {
        size_t j = Object::keyHash(*keys[k]) & (cap - 1);
        while (idx[j]) j = (j + 1) & (cap - 1);
        idx[j] = k + 1;
    }
}

void Shape::build() const {
    if (table_) return;   // (its first count_ never change: a table only grows past them)
    // The one before it ends its table: this one's key goes on the end of it.
    if (parent_ && parent_->table_ && parent_->table_->keys.size() == parent_->count_) {
        table_ = parent_->table_;
        Table& t = *table_;
        t.keys.push_back(&key_);
        if (t.keys.size() <= 8) return;
        if (t.idx.size() < t.keys.size() * 2) {
            t.index();
        } else {
            const size_t mask = t.idx.size() - 1;
            size_t j = Object::keyHash(key_) & mask;
            while (t.idx[j]) j = (j + 1) & mask;
            t.idx[j] = count_;
        }
        return;
    }
    table_ = std::make_shared<Table>();
    Table& t = *table_;
    t.keys.assign(count_, nullptr);
    size_t i = count_;
    for (const Shape* s = this; s && s->count_; s = s->parent_) t.keys[--i] = &s->key_;
    if (count_ > 8) t.index();
}

ptrdiff_t Shape::find(const PropertyKey& key, size_t hash) const {
    if (!count_) return -1;
    if (count_ <= 8) {
        // From the last added back: the keys' hashes first, kept in the keys.
        const Shape* s = this;
        for (uint32_t i = count_; i-- > 0; s = s->parent_)
            if (Object::keyHash(s->key_) == hash && s->key_ == key) return static_cast<ptrdiff_t>(i);
        return -1;
    }
    build();
    const Table& t = *table_;
    const size_t mask = t.idx.size() - 1;
    for (size_t j = hash & mask;; j = (j + 1) & mask) {
        const uint32_t at = t.idx[j];
        if (!at) return -1;
        if (at > count_) continue;   // a later shape's on the same line (not this one's)
        const PropertyKey& k = *t.keys[at - 1];
        if (Object::keyHash(k) == hash && k == key) return at - 1;
    }
}

Shape* Shape::with(const PropertyKey& key, size_t hash, bool prototype) {
    if (next_idx_.empty()) {
        for (auto& [h, next] : next_)
            if (h == hash && next->key_ == key) return next.get();
    } else {
        const size_t mask = next_idx_.size() - 1;
        for (size_t j = hash & mask; next_idx_[j]; j = (j + 1) & mask) {
            auto& [h, next] = next_[next_idx_[j] - 1];
            if (h == hash && next->key_ == key) return next.get();
        }
    }
    // Too many keys, or too many ways on from here (an object used as a map, its keys
    // whatever comes): the object holds its own. The empty shape is every object's
    // start, so it goes many ways (a page's every kind of object: its first key);
    // capping it at 64 like the rest put all but a page's first 64 kinds in their own
    // keys (react's fibers: every field a hash probe, no access remembered).
    thread_local size_t made = 0;
    // And the shapes one key in go many ways too: every prototype starts with its
    // constructor, then its own first method (past 64 classes, String.prototype's and a
    // page's own were holding their keys themselves).
    const size_t ways = count_ == 0 || prototype ? kMaxFirstKeys : count_ == 1 ? kMaxSecondKeys : 64;
    if (count_ >= kMaxKeys || next_.size() >= ways || made >= 500'000) {
        t_shape_refused = count_ >= kMaxKeys ? "too many keys" : next_.size() >= ways ? "too many ways on" : "too many shapes made";
        t_shapes_made = made;
        return nullptr;
    }
    ++made;
    auto s = std::make_unique<Shape>();
    s->parent_ = this;
    s->key_ = key;
    (void)Object::keyHash(s->key_);
    s->count_ = count_ + 1;
    s->symbol_keys_ = symbol_keys_ || key.symbol != nullptr;
    s->digit_keys_ = digit_keys_ || (!key.isSymbol() && !key.name.empty() && key.name[0] >= u'0' && key.name[0] <= u'9');
    next_.emplace_back(hash, std::move(s));
    // Many ways on: found by hash, not one by one.
    if (next_.size() > 16 && next_idx_.size() < next_.size() * 2) {
        size_t cap = 64;
        while (cap < next_.size() * 2) cap *= 2;
        next_idx_.assign(cap, 0);
        for (uint32_t i = 0; i < next_.size(); ++i) {
            size_t j = next_[i].first & (cap - 1);
            while (next_idx_[j]) j = (j + 1) & (cap - 1);
            next_idx_[j] = i + 1;
        }
    } else if (!next_idx_.empty()) {
        const size_t mask = next_idx_.size() - 1;
        size_t j = hash & mask;
        while (next_idx_[j]) j = (j + 1) & mask;
        next_idx_[j] = static_cast<uint32_t>(next_.size());
    }
    return next_.back().second.get();
}

// Its shape with key added. Past the ways a shape may go on (64 from two keys in), a
// prototype may still go as many as the empty shape: a page's classes' prototypes start
// alike (youtube.com's: past 64 of them each held its own keys, and no get through them
// was remembered). (Asked only when the plain way says no.)
Shape* Object::withKey(const PropertyKey& key, size_t hash) const {
    if (Shape* next = shape_->with(key, hash)) return next;
    return prototypeLike() ? shape_->with(key, hash, true) : nullptr;
}

bool Object::prototypeLike() const {
    thread_local const PropertyKey k_constructor(u"constructor");
    return shape_ && shape_->find(k_constructor, keyHash(k_constructor)) >= 0;
}

void Object::ownKeysNow() {
    if (!shape_) return;
    // (XWEB_LOOKUP_STATS: a prototype losing its shape, and why: none of its gets are
    // remembered from then on.)
    static const bool stats = std::getenv("XWEB_LOOKUP_STATS") != nullptr;
    if (stats) [[unlikely]] {
        thread_local const PropertyKey k_ctor(u"constructor"), k_name(u"name");
        if (const Property* c = shape_->find(k_ctor, keyHash(k_ctor)) >= 0 ? &values_[static_cast<size_t>(shape_->find(k_ctor, keyHash(k_ctor)))] : nullptr;
            c && !(c->flags & kAccessor) && c->value.isObject()) {
            std::string named;
            if (const Property* n = c->value.asObject()->own(k_name); n && n->value.isString()) named = utf8(n->value.asString());
            std::fprintf(stderr, "[lookups] prototype of %s lost its shape at %zu keys: %s (%zu shapes made)\n", named.c_str(), values_.size(),
                         t_shape_refused ? t_shape_refused : "a delete", t_shapes_made);
        }
        t_shape_refused = nullptr;
    }
    dict().props.clear();
    dict().props.reserve(values_.size() + 1);
    for (size_t i = 0; i < values_.size(); ++i) dict().props.emplace_back(shape_->keyAt(i), std::move(values_[i]));
    values_.clear();
    values_.shrink_to_fit();
    shape_ = nullptr;
    dict().index.clear();
    dict().dead = 0;
    if (dict().props.size() > kScanMax) reindex();
}

ptrdiff_t Object::find(const PropertyKey& key, size_t hash, bool hashed) const noexcept {
    if (later_) {
        if (!isFunctionsOwn(key)) return -1;
        makeOwn();
    }
    if (shape_) return shape_->find(key, hashed ? hash : keyHash(key));
    if (dict().index.empty()) {
        // By hash first (each key's is kept once worked out): one compare per property,
        // not a string compare.
        const size_t h = hashed ? hash : keyHash(key);
        for (size_t i = 0; i < dict().props.size(); ++i) {
            const PropertyKey& k = dict().props[i].first;
            if (keyHash(k) != h) continue;
            if (dict().props[i].second.flags != kTombstone && k == key) return static_cast<ptrdiff_t>(i);
        }
        return -1;
    }
    const size_t mask = dict().index.size() - 1;
    const size_t h = hashed ? hash : keyHash(key);
    for (size_t i = h & mask;; i = (i + 1) & mask) {
        const uint32_t at = dict().index[i];
        if (!at) return -1;
        const auto& [k, p] = dict().props[at - 1];
        // The stored keys' hashes were worked out when they were placed: most probes
        // that aren't it are turned down without comparing the names.
        if (k.hash && k.hash != h) continue;
        if (p.flags != kTombstone && k == key) return at - 1;
    }
}

void Object::place(uint32_t pos) noexcept {
    const size_t mask = dict().index.size() - 1;
    size_t i = keyHash(dict().props[pos].first) & mask;
    while (dict().index[i]) i = (i + 1) & mask;
    dict().index[i] = pos + 1;
}

// Drops the tombstones and, for a big object, builds the index afresh (at most half full).
void Object::reindex() {
    if (dict().dead) {
        std::erase_if(dict().props, [](const auto& e) { return e.second.flags == kTombstone; });
        dict().dead = 0;
    }
    dict().index.clear();
    if (dict().props.size() <= kScanMax) return;
    size_t cap = 32;
    while (cap < dict().props.size() * 2) cap *= 2;
    dict().index.assign(cap, 0);
    for (uint32_t i = 0; i < dict().props.size(); ++i) place(i);
}

Property* Object::own(const PropertyKey& key) {
    const ptrdiff_t at = find(key);
    if (at < 0) return nullptr;
    return shape_ ? &values_[static_cast<size_t>(at)] : &dict().props[static_cast<size_t>(at)].second;
}

Property* Object::ownAt(size_t pos, const PropertyKey& key, size_t hash) noexcept {
    if (shape_) {
        if (pos >= values_.size()) return nullptr;
        const PropertyKey& k = shape_->keyAt(pos);
        return keyHash(k) == hash && k == key ? &values_[pos] : nullptr;
    }
    if (pos >= dict().props.size()) return nullptr;
    auto& [k, p] = dict().props[pos];
    if (p.flags == kTombstone || k.isSymbol() != key.isSymbol() || keyHash(k) != hash || k.name.size() != key.name.size()) return nullptr;
    return &p;
}

const Property* Object::ownHashed(const PropertyKey& key, size_t hash) const {
    const ptrdiff_t at = find(key, hash, true);
    if (at < 0) return nullptr;
    return shape_ ? &values_[static_cast<size_t>(at)] : &dict().props[static_cast<size_t>(at)].second;
}

const Property* Object::own(const PropertyKey& key) const {
    const ptrdiff_t at = find(key);
    if (at < 0) return nullptr;
    return shape_ ? &values_[static_cast<size_t>(at)] : &dict().props[static_cast<size_t>(at)].second;
}

Property& Object::define(const PropertyKey& key, Property p) {
    if (later_) makeOwn();
    if (shape_) {
        const size_t h = keyHash(key);
        if (const ptrdiff_t at = shape_->find(key, h); at >= 0) {
            values_[static_cast<size_t>(at)] = std::move(p);
            return values_[static_cast<size_t>(at)];
        }
        if (Shape* next = withKey(key, h)) {
            shape_ = next;
            values_.push_back(std::move(p));
            return values_.back();
        }
        ownKeysNow();
    }
    if (const ptrdiff_t at = find(key); at >= 0) {
        dict().props[static_cast<size_t>(at)].second = std::move(p);
        return dict().props[static_cast<size_t>(at)].second;
    }
    dict().props.emplace_back(key, std::move(p));
    if (dict().props.size() > kScanMax && dict().index.size() < dict().props.size() * 2) reindex();
    else if (!dict().index.empty()) place(static_cast<uint32_t>(dict().props.size() - 1));
    return dict().props.back().second;
}

Value NativeSlot::operator()(Runtime& rt, const Value& this_value, std::span<const Value> args) const { return (*fn_)(rt, this_value, args); }

Property& Object::defineNew(const PropertyKey& key, Property p) {
    if (later_) makeOwn();
    if (shape_) {
        if (Shape* next = withKey(key, keyHash(key))) {
            shape_ = next;
            values_.push_back(std::move(p));
            return values_.back();
        }
        ownKeysNow();
    }
    dict().props.emplace_back(key, std::move(p));
    if (dict().props.size() > kScanMax && dict().index.size() < dict().props.size() * 2) reindex();
    else if (!dict().index.empty()) place(static_cast<uint32_t>(dict().props.size() - 1));
    return dict().props.back().second;
}

bool Object::remove(const PropertyKey& key) {
    if (later_) makeOwn();
    if (find(key) < 0) return false;
    // Its first few deletes keep it a shape: the rest of its keys, in their order, from the
    // empty shape (as another object made with only those would have). Without that a
    // delete left it holding its own keys for good, and no get on it or through it was
    // remembered: youtube.com's polyfill takes one property off Node.prototype and one off
    // Element.prototype, and from then on each element's nodeType, tagName, getAttribute
    // and the like was looked up all the way along its prototypes, some 700,000 times a
    // load (it takes off and puts back dozens). A prototype (one with its own constructor)
    // as many times as it likes; another only its first few, as one used as a map would
    // otherwise make a shape for each delete.
    const bool prototype = prototypeLike();
    if (shape_ && shape_->count() <= kReshapeKeys && rare().reshaped < (prototype ? kPrototypeReshapes : kReshapes)) {
        const size_t at = static_cast<size_t>(shape_->find(key, keyHash(key)));
        const Shape* root = shape_;
        while (root->parent()) root = root->parent();
        Shape* s = const_cast<Shape*>(root);
        for (size_t i = 0; s && i < shape_->count(); ++i)
            if (i != at) {
                const PropertyKey k = shape_->keyAt(i);
                s = s->with(k, keyHash(k), prototype);
            }
        if (s) {
            ++rare().reshaped;
            values_.erase(values_.begin() + static_cast<ptrdiff_t>(at));
            shape_ = s;
            return true;
        }
    }
    t_shape_refused = nullptr;   // (a delete, not a shape refused)
    ownKeysNow();   // (a shape is only ever added to)
    const ptrdiff_t at = find(key);
    if (at < 0) return false;
    auto& [k, p] = dict().props[static_cast<size_t>(at)];
    p = Property{};
    p.flags = kTombstone;
    k = PropertyKey();
    ++dict().dead;
    // The tombstone keeps its place in the probe chains until the next compaction.
    if (dict().dead > 8 && dict().dead * 2 > dict().props.size()) reindex();
    return true;
}

std::vector<PropertyKey> Object::ownKeys() const {
    if (later_) makeOwn();
    std::vector<PropertyKey> out;
    std::vector<std::pair<int64_t, PropertyKey>> indexed;
    if (cls == ObjectClass::TypedArray)
        for (size_t i = 0, n = typedLength(this); i < n; ++i) out.emplace_back(indexKey(i));
    for (size_t i = 0; i < elements.size(); ++i)
        if (!elements[i].isEmpty()) out.emplace_back(indexKey(i));
    forEachOwn([&](const PropertyKey& k, const Property&) {
        if (!k.isSymbol())
            if (const int64_t i = arrayIndex(k.name); i >= 0) indexed.emplace_back(i, k);
    });
    std::sort(indexed.begin(), indexed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (auto& [i, k] : indexed) out.push_back(k);
    if (cls == ObjectClass::String && primitive.isString()) {
        // A String object's characters come first.
        std::vector<PropertyKey> chars;
        for (size_t i = 0; i < primitive.asString().size(); ++i) chars.emplace_back(indexKey(i));
        out.insert(out.begin(), chars.begin(), chars.end());
    }
    forEachOwn([&](const PropertyKey& k, const Property&) {
        if (!k.isSymbol() && arrayIndex(k.name) < 0 && !isPrivateKey(k)) out.push_back(k);
    });
    forEachOwn([&](const PropertyKey& k, const Property&) {
        if (k.isSymbol()) out.push_back(k);
    });
    return out;
}


// ── The runtime ───────────────────────────────────────────────────────────────

Runtime::~Runtime() {
    // Suspended coroutines' frames unwind first, while everything they refer to is there.
    for (size_t i = 0; i < cells_.size(); ++i)
        if (auto* o = dynamic_cast<Object*>(cells_[i]); o && o->co) unwindCoroutine(*o->co);
    for (Cell* c : cells_) delete c;
    for (Cell* c : dead_) delete c;
    for (Env* e : env_pool) delete e;
}

Object* Runtime::newObject(Object* proto) { return allocate<Object>(proto ? proto : object_prototype); }

Object* Runtime::newArray(std::vector<Value> elements) {
    Object* a = allocate<Object>(array_prototype, ObjectClass::Array);
    a->elements = std::move(elements);
    return a;
}

Object* Runtime::newFunction(std::u16string name, int length, NativeFunction fn, bool constructor) {
    Object* f = allocate<Object>(function_prototype, ObjectClass::Function);
    f->native = std::move(fn);
    f->constructor = constructor;
    f->define(u"length", {Value::number(length), nullptr, nullptr, kConfigurable});
    f->define(u"name", {Value::string(std::move(name)), nullptr, nullptr, kConfigurable});
    return f;
}

Symbol* Runtime::newSymbol(std::u16string description, bool has) { return allocate<Symbol>(std::move(description), has); }

void Runtime::put(Object* o, const PropertyKey& key, Value v, uint8_t flags) { o->define(key, {std::move(v), nullptr, nullptr, flags}); }

void Runtime::method(Object* o, const char16_t* name, int length, NativeFunction fn) {
    put(o, name, Value::object(newFunction(name, length, std::move(fn))));
}

std::u16string stackLine() {
    // "url:line:col" for a place, or nothing.
    const auto where = [](const ThrowSite& site) -> std::u16string {
        if (!site.url || site.line == 0) return {};
        uint32_t col = 1;
        if (site.line_starts && site.line - 1 < site.line_starts->size() && site.offset >= (*site.line_starts)[site.line - 1])
            col = site.offset - (*site.line_starts)[site.line - 1] + 1;
        return utf16(site.url->empty() ? std::string("<anonymous>") : *site.url) + u":" + utf16(std::to_string(site.line)) + u":" +
               utf16(std::to_string(col));
    };
    // As V8 writes frames, which pages' own error handling knows how to read: the
    // innermost function where it is now, then each caller where it made the call.
    std::u16string out;
    const ThrowSite* here = &throwSite();
    size_t frames = 0;
    for (size_t i = callFrames().size(); i-- > 0 && frames < 10; ++frames) {
        const std::u16string at = where(*here);
        if (at.empty()) break;
        const std::u16string& name = *callFrames()[i].name;
        out += u"\n    at " + (name.empty() ? at : name + u" (" + at + u")");
        here = &callFrames()[i].site;
    }
    if (frames < 10) {
        const std::u16string at = where(*here);
        if (!at.empty()) out += u"\n    at " + at;
    }
    return out;
}

Object* Runtime::newError(const char* kind, const std::string& message) {
    const auto it = error_prototypes.find(kind);
    Object* e = allocate<Object>(it != error_prototypes.end() ? it->second : error_prototype, ObjectClass::Error);
    put(e, u"message", Value::string(utf16(message)));
    const std::u16string stack = utf16(std::string(kind) + ": " + message) + stackLine();
    put(e, u"stack", Value::string(stack));
    return e;
}

// XWEB_DEBUG_ERRORS=1: each error the engine throws, and where, even one a script catches
// (a page that reports its own errors, without a stack, hides where it went wrong).
void Runtime::throwError(const char* kind, const std::string& message) {
    static const bool debug = std::getenv("XWEB_DEBUG_ERRORS") != nullptr;
    Object* error = newError(kind, message);
    if (debug) {
        std::string where;
        if (const Property* p = error->own(PropertyKey(u"stack")); p && p->value.isString()) where = utf8(p->value.asString());
        for (char& c : where)
            if (c == '\n') c = ' ';
        std::fprintf(stderr, "[js-error] %s: %s | %s\n", kind, message.c_str(), where.substr(0, 3000).c_str());
    }
    throw Thrown{Value::object(error)};
}

void Runtime::stepSlow() {
    if ((steps_ & 0x3FFF) == 0) {
        if (on_breathe) on_breathe();
        // XWEB_DEBUG_HOT=1: which script's functions are at it, by where it is every 16384
        // steps; the first few told each 200 of them.
        static const bool hot = std::getenv("XWEB_DEBUG_HOT") != nullptr;
        if (hot) {
            static std::map<std::string, int> at, whose;
            static int n = 0;
            const ThrowSite& t = throwSite();
            size_t line = 0;
            if (t.line_starts && t.line && t.line <= t.line_starts->size()) line = (*t.line_starts)[t.line - 1];
            const std::string url = t.url ? t.url->substr(0, 70) : "?";
            ++at[url + ":" + std::to_string(t.line) + ":" + std::to_string(t.offset >= line ? t.offset - line : 0)];
            std::string calls;
            // (XWEB_DEBUG_HOT_DEPTH=n: that many calls out, not 6.)
            static const size_t depth = std::getenv("XWEB_DEBUG_HOT_DEPTH") ? std::strtoul(std::getenv("XWEB_DEBUG_HOT_DEPTH"), nullptr, 10) : 6;
            for (size_t i = callFrames().size(), k = 0; i-- > 0 && k < depth; ++k) calls += (k ? " < " : "") + (callFrames()[i].name ? utf8(*callFrames()[i].name) : "");
            ++whose[calls];
            if (++n % 200 == 0)
                for (const auto* m : {&at, &whose}) {
                    std::vector<std::pair<int, std::string>> top;
                    for (const auto& [k, v] : *m) top.emplace_back(v, k);
                    std::sort(top.rbegin(), top.rend());
                    for (size_t i = 0; i < std::min<size_t>(top.size(), 8); ++i) std::fprintf(stderr, "[hot] %5.1f%% %s\n", 100.0 * top[i].first / n, top[i].second.c_str());
                }
        }
    }
    // Where it was when stopped, to know which script (its stack line, without the "at").
    if (steps_ > step_budget_) {
        std::string where = utf8(stackLine());
        const size_t at = where.find("at ");
        if (at != std::string::npos) {
            where = where.substr(at + 3);
            if (const size_t nl = where.find('\n'); nl != std::string::npos) where.resize(nl);   // the innermost frame
            if (where.ends_with(")"))
                if (const size_t open = where.rfind(" ("); open != std::string::npos) where = where.substr(open + 2, where.size() - open - 3);
        }
        throw Terminated{"the script ran too long" + (at == std::string::npos ? std::string() : " (" + where + ")")};
    }
}

bool Runtime::isCallable(const Value& v) const {
    if (!v.isObject()) return false;
    const Object* o = v.asObject();
    return o->cls == ObjectClass::Function || (o->cls == ObjectClass::Proxy && (o->iter_kind & 1));
}

bool Runtime::isConstructor(const Value& v) const {
    return isCallable(v) && v.asObject()->constructor;
}

// ── Property access ──

namespace {

// A String object's (or a string's) characters, as properties.
bool stringIndex(const Value& prim, const PropertyKey& key, Value& out) {
    if (key.isSymbol() || !prim.isString()) return false;
    const int64_t i = arrayIndex(key.name);
    const std::u16string_view s = prim.stringView();   // (a slice stays one)
    if (i >= 0 && static_cast<size_t>(i) < s.size()) {
        out = Value::string(std::u16string(1, s[static_cast<size_t>(i)]));
        return true;
    }
    if (key.name == u"length") {
        out = Value::number(static_cast<double>(s.size()));
        return true;
    }
    return false;
}

}  // namespace

Value Runtime::get(Object* o, const PropertyKey& key, const Value& receiver) {
    for (Object* cur = o; cur; cur = cur->prototype) {
        if (cur->cls == ObjectClass::Proxy) return proxyGet(*this, cur, key, receiver);
        if (!key.isSymbol()) {
            if (cur->cls == ObjectClass::TypedArray) {
                double index;
                if (typedKey(key, index)) return typedGet(cur, index);
            }
            if (cur->cls == ObjectClass::Array || !cur->elements.empty()) {
                if (key.name == u"length" && cur->cls == ObjectClass::Array) return Value::number(static_cast<double>(cur->elements.size()));
                const int64_t i = arrayIndex(key.name);
                if (i >= 0 && static_cast<size_t>(i) < cur->elements.size() && !cur->elements[static_cast<size_t>(i)].isEmpty())
                    return cur->elements[static_cast<size_t>(i)];
            }
            if (cur->cls == ObjectClass::String) {
                Value v;
                if (stringIndex(cur->primitive, key, v)) return v;
            }
        }
        if (const Property* p = cur->own(key)) {
            if (p->flags & kAccessor) {
                if (p->getter) return call(Value::object(p->getter), receiver, {});
                if (isPrivateKey(key)) throwError("TypeError", shownKey(key) + " has no getter");
                return Value::undefined();
            }
            return p->value;
        }
    }
    if (isPrivateKey(key)) throwError("TypeError", "can't read private member " + shownKey(key) + " of an object whose class didn't declare it");
    return Value::undefined();
}

std::string shownKey(const PropertyKey& k) {
    if (k.isSymbol()) return "symbol";
    if (isPrivateKey(k)) {
        const std::u16string& s = k.name.get();
        return utf8(s.substr(1, s.find(kPrivateMark, 1) - 1));
    }
    return utf8(k.name);
}

// A class's field, put on its new object (or on the class itself).
void defineField(Object* o, const PropertyKey& key, const Value& v) {
    if (!isPrivateKey(key)) {
        o->define(key, {v});
        return;
    }
    // (There already: from the same class's code run twice, a mixin put on itself. The names
    // are one class's text's, so it's the later's; the standard has two.)
    o->define(key, {v, nullptr, nullptr, kWritable});
}

Value Runtime::get(const Value& base, const PropertyKey& key) {
    switch (base.type()) {
        case Value::Type::Object: return get(base.asObject(), key, base);
        case Value::Type::String: {
            Value v;
            if (stringIndex(base, key, v)) return v;
            return get(string_prototype, key, base);
        }
        case Value::Type::Number: return get(number_prototype, key, base);
        case Value::Type::Boolean: return get(boolean_prototype, key, base);
        case Value::Type::Symbol: return get(symbol_prototype, key, base);
        case Value::Type::BigInt: return get(bigint_prototype, key, base);
        default:
            throwError("TypeError", "can't read property '" + shownKey(key) + "' of " +
                                        (base.isNull() ? "null" : "undefined"));
    }
}

bool Runtime::has(Object* o, const PropertyKey& key) {
    for (Object* cur = o; cur; cur = cur->prototype) {
        if (cur->cls == ObjectClass::Proxy) return proxyHas(*this, cur, key);
        if (!key.isSymbol()) {
            if (cur->cls == ObjectClass::TypedArray) {
                double index;
                if (typedKey(key, index)) return typedValidIndex(cur, index);
            }
            if (cur->cls == ObjectClass::Array && key.name == u"length") return true;
            const int64_t i = arrayIndex(key.name);
            if (i >= 0 && static_cast<size_t>(i) < cur->elements.size() && !cur->elements[static_cast<size_t>(i)].isEmpty()) return true;
            if (cur->cls == ObjectClass::String) {
                Value v;
                if (stringIndex(cur->primitive, key, v)) return true;
            }
        }
        if (cur->own(key)) return true;
    }
    return false;
}

bool Runtime::set(Object* o, const PropertyKey& key, const Value& v, const Value& receiver) {
    // The usual case: an ordinary object's own writable property, set on it. (Found once,
    // not by the walk up the chain and again on the receiver.)
    if ((o->cls == ObjectClass::Ordinary || o->cls == ObjectClass::Function) && receiver.isObject() && receiver.asObject() == o)
        if (Property* own = o->own(key); own && !(own->flags & kAccessor) && (own->flags & kWritable)) {
            own->value = v;
            return true;
        }
    if (o->cls == ObjectClass::Proxy) return proxySet(*this, o, key, v, receiver);
    // A typed array's elements: never up the chain, never a new property.
    if (!key.isSymbol() && o->cls == ObjectClass::TypedArray) {
        double index;
        if (typedKey(key, index)) {
            if (receiver.isObject() && receiver.asObject() == o) {
                typedSet(*this, o, index, v);
                return true;
            }
            if (!typedValidIndex(o, index)) return true;
        }
    }
    // An array's elements and length.
    if (!key.isSymbol() && o->cls == ObjectClass::Array && receiver.isObject() && receiver.asObject() == o) {
        if (key.name == u"length") {
            const double n = toNumber(v);
            if (n < 0 || n != std::floor(n) || n > 4294967295.0) throwError("RangeError", "invalid array length");
            if (o->length_readonly) return n == static_cast<double>(o->elements.size());
            if (n > 100'000'000) throwError("RangeError", "array too long");
            // Elements kept as properties (special flags) go too, down to one that can't.
            size_t to = static_cast<size_t>(n);
            bool stopped = false;
            if (to < o->elements.size()) {
                std::vector<std::pair<int64_t, PropertyKey>> above;
                for (const PropertyKey& k : o->ownKeys())
                    if (!k.isSymbol())
                        if (const int64_t i = arrayIndex(k.name); i >= 0 && static_cast<size_t>(i) >= to) above.emplace_back(i, k);
                std::sort(above.begin(), above.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                for (const auto& [i, k] : above) {
                    const Property* p = o->own(k);
                    if (p && !(p->flags & kConfigurable)) {
                        to = static_cast<size_t>(i) + 1;
                        stopped = true;
                        break;
                    }
                    o->remove(k);
                }
            }
            o->elements.resize(to, Value::empty());
            return !stopped;
        }
        const int64_t i = arrayIndex(key.name);
        if (i >= 0 && o->length_readonly && static_cast<size_t>(i) >= o->elements.size()) return false;
        if (i >= 0 && !o->own(key)) {
            if (!o->extensible && static_cast<size_t>(i) >= o->elements.size()) return false;
            // A frozen array's elements are read-only (its dense part has no flags of its own).
            if (!o->extensible && !o->elements[static_cast<size_t>(i)].isEmpty() && o->own(u"__frozen")) return false;
            if (static_cast<size_t>(i) >= o->elements.size()) {
                // Far past its end, it's used as a table by number (Cesium's shaders by
                // their flags): that one's kept by itself, not with all the nothing before
                // it. (Its length doesn't count it.)
                if (static_cast<size_t>(i) >= o->elements.size() + 10'000'000) {
                    Property far;
                    far.value = v;
                    far.flags = kDefaultFlags;
                    o->define(key, far);
                    return true;
                }
                if (i > 100'000'000) throwError("RangeError", "array too long");
                o->elements.resize(static_cast<size_t>(i) + 1, Value::empty());
            }
            o->elements[static_cast<size_t>(i)] = v;
            return true;
        }
    }
    // A setter or a read-only property up the chain decides (a proxy there, its handler).
    for (Object* cur = o; cur; cur = cur->prototype) {
        if (cur != o && cur->cls == ObjectClass::Proxy) return proxySet(*this, cur, key, v, receiver);
        if (const Property* p = cur->own(key)) {
            if (p->flags & kAccessor) {
                if (!p->setter) return false;
                call(Value::object(p->setter), receiver, std::span<const Value>(&v, 1));
                return true;
            }
            if (!(p->flags & kWritable)) return false;
            break;
        }
        if (cur->cls == ObjectClass::String && !key.isSymbol()) {
            Value tmp;
            if (stringIndex(cur->primitive, key, tmp)) return false;
        }
    }
    if (!receiver.isObject()) return false;
    Object* r = receiver.asObject();
    if (isPrivateKey(key) && !r->own(key)) throwError("TypeError", "can't write private member " + shownKey(key) + " of an object whose class didn't declare it");
    if (r != o && r->cls == ObjectClass::Proxy) {
        // The receiver is a proxy (Reflect.set, or a proxy in a prototype chain): define
        // the property on it through its handler.
        Property existing;
        if (getOwnProperty(r, key, existing)) {
            if ((existing.flags & kAccessor) || !(existing.flags & kWritable)) return false;
            Object* d = newObject();
            put(d, u"value", v, kDefaultFlags);
            return defineOwnProperty(r, key, Value::object(d), false);
        }
        Object* d = newObject();
        put(d, u"value", v, kDefaultFlags);
        put(d, u"writable", Value::boolean(true), kDefaultFlags);
        put(d, u"enumerable", Value::boolean(true), kDefaultFlags);
        put(d, u"configurable", Value::boolean(true), kDefaultFlags);
        return defineOwnProperty(r, key, Value::object(d), false);
    }
    if (Property* own = r->own(key)) {
        if (own->flags & kAccessor || !(own->flags & kWritable)) return false;
        own->value = v;
        return true;
    }
    if (!r->extensible) return false;
    // An index or length reached through the chain: the array's own fast path above.
    // (Any other name is an ordinary property: going round again would never end.)
    if (!key.isSymbol() && r->cls == ObjectClass::Array && r != o && (arrayIndex(key.name) >= 0 || key.name == u"length"))
        return set(r, key, v, receiver);
    r->define(key, {v, nullptr, nullptr, kDefaultFlags});
    return true;
}

void Runtime::set(const Value& base, const PropertyKey& key, const Value& v, bool strict) {
    bool ok;
    if (base.isObject()) {
        ok = set(base.asObject(), key, v, base);
    } else if (base.isNullish()) {
        throwError("TypeError", "can't set property '" + shownKey(key) + "' of " +
                                    (base.isNull() ? "null" : "undefined"));
    } else {
        Object* proto = base.isString() ? string_prototype : base.isNumber() ? number_prototype : base.isBoolean() ? boolean_prototype : symbol_prototype;
        ok = set(proto, key, v, base);
    }
    if (!ok && strict) throwError("TypeError", "can't assign to read-only property '" + shownKey(key) + "'");
}

bool Runtime::deleteProperty(Object* o, const PropertyKey& key) {
    if (o->cls == ObjectClass::Proxy) return proxyDelete(*this, o, key);
    if (!key.isSymbol() && o->cls == ObjectClass::TypedArray) {
        double index;
        if (typedKey(key, index)) return !typedValidIndex(o, index);
    }
    if (!key.isSymbol()) {
        const int64_t i = arrayIndex(key.name);
        // A hole in the dense part may be a special element (an accessor, odd flags)
        // kept in the property map: that one is deleted as a property, below.
        if (i >= 0 && static_cast<size_t>(i) < o->elements.size() && !o->elements[static_cast<size_t>(i)].isEmpty()) {
            if (!o->extensible && o->cls == ObjectClass::Array && !o->elements[static_cast<size_t>(i)].isEmpty()) {
                // A frozen array keeps its elements.
                if (o->own(u"__frozen")) return false;
            }
            o->elements[static_cast<size_t>(i)] = Value::empty();
            return true;
        }
        if (o->cls == ObjectClass::Array && key.name == u"length") return false;
    }
    const Property* p = o->own(key);
    if (!p) return true;
    if (!(p->flags & kConfigurable)) return false;
    o->remove(key);
    return true;
}

uint64_t Runtime::lengthOf(Object* o) {
    if (o->cls == ObjectClass::Array) return o->elements.size();
    const double n = toIntegerOrInfinity(get(o, u"length", Value::object(o)));
    if (n <= 0) return 0;
    return static_cast<uint64_t>(std::min(n, 9007199254740991.0));
}

// ── Conversions ──

bool Runtime::toBoolean(const Value& v) const {
    switch (v.type()) {
        case Value::Type::Boolean: return v.asBoolean();
        case Value::Type::Number: return v.asNumber() != 0 && !std::isnan(v.asNumber());
        case Value::Type::String: return !v.asString().empty();
        case Value::Type::Object: return !v.asObject()->html_dda;
        case Value::Type::Symbol: return true;
        case Value::Type::BigInt: return v.bigintDigits().size() > 1;   // a sign and no limbs is 0n
        default: return false;
    }
}

double Runtime::stringToNumber(std::u16string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && (isJsSpace(s[b]) || isLineTerminator(s[b]))) ++b;
    while (e > b && (isJsSpace(s[e - 1]) || isLineTerminator(s[e - 1]))) --e;
    s = s.substr(b, e - b);
    if (s.empty()) return 0;
    if (s.size() > 2 && s[0] == u'0') {
        const char16_t k = static_cast<char16_t>(s[1] | 0x20);
        const int base = k == u'x' ? 16 : k == u'o' ? 8 : k == u'b' ? 2 : 0;
        if (base) {
            double v = 0;
            for (size_t i = 2; i < s.size(); ++i) {
                const char16_t c = s[i];
                int d = (c >= u'0' && c <= u'9') ? c - u'0' : (c >= u'a' && c <= u'f') ? c - u'a' + 10 : (c >= u'A' && c <= u'F') ? c - u'A' + 10 : 99;
                if (d >= base) return std::nan("");
                v = v * base + d;
            }
            return v;
        }
    }
    std::string ascii;
    size_t i = 0;
    if (s[0] == u'+' || s[0] == u'-') ascii += static_cast<char>(s[i++]);
    if (s.substr(i) == u"Infinity") return ascii == "-" ? -INFINITY : INFINITY;
    bool digits = false;
    while (i < s.size() && s[i] >= u'0' && s[i] <= u'9') { ascii += static_cast<char>(s[i++]); digits = true; }
    if (i < s.size() && s[i] == u'.') {
        ascii += '.';
        ++i;
        while (i < s.size() && s[i] >= u'0' && s[i] <= u'9') { ascii += static_cast<char>(s[i++]); digits = true; }
    }
    if (!digits) return std::nan("");
    if (i < s.size() && (s[i] == u'e' || s[i] == u'E')) {
        ascii += 'e';
        ++i;
        if (i < s.size() && (s[i] == u'+' || s[i] == u'-')) ascii += static_cast<char>(s[i++]);
        bool exp = false;
        while (i < s.size() && s[i] >= u'0' && s[i] <= u'9') { ascii += static_cast<char>(s[i++]); exp = true; }
        if (!exp) return std::nan("");
    }
    if (i != s.size()) return std::nan("");
    return std::strtod(ascii.c_str(), nullptr);
}

std::u16string Runtime::numberToString(double d, int radix) {
    if (std::isnan(d)) return u"NaN";
    if (d == 0) return u"0";
    if (std::isinf(d)) return d < 0 ? u"-Infinity" : u"Infinity";
    // A whole number that a double holds exactly: its digits, at once (keys, counters and
    // sizes turned to text, which is most of what's asked).
    if (radix == 10 && std::fabs(d) < 9007199254740992.0 && d == std::trunc(d)) {
        char16_t digits[20];
        size_t at = 20;
        for (uint64_t u = static_cast<uint64_t>(std::fabs(d)); u; u /= 10) digits[--at] = static_cast<char16_t>(u'0' + u % 10);
        if (d < 0) digits[--at] = u'-';
        return std::u16string(digits + at, 20 - at);
    }
    if (d < 0) return u"-" + numberToString(-d, radix);
    if (radix != 10) {
        std::u16string out;
        double ip = std::floor(d), fp = d - ip;
        if (ip == 0) out = u"0";
        while (ip >= 1) {
            const int digit = static_cast<int>(std::fmod(ip, radix));
            out.insert(out.begin(), static_cast<char16_t>(digit < 10 ? u'0' + digit : u'a' + digit - 10));
            ip = std::floor(ip / radix);
        }
        if (fp > 0) {
            out += u'.';
            for (int k = 0; k < 52 && fp > 0; ++k) {
                fp *= radix;
                const int digit = static_cast<int>(fp);
                fp -= digit;
                out += static_cast<char16_t>(digit < 10 ? u'0' + digit : u'a' + digit - 10);
            }
        }
        return out;
    }
    // The shortest digits that read back as d, placed as Number::toString says.
    char buf[64];
    const auto res = std::to_chars(buf, buf + sizeof buf, d, std::chars_format::scientific);
    std::string sci(buf, res.ptr);
    const size_t epos = sci.find('e');
    std::string mant = sci.substr(0, epos);
    const int exp = std::stoi(sci.substr(epos + 1));
    mant.erase(std::remove(mant.begin(), mant.end(), '.'), mant.end());
    const int k = static_cast<int>(mant.size());
    const int n = exp + 1;
    std::string out;
    if (k <= n && n <= 21) {
        out = mant + std::string(static_cast<size_t>(n - k), '0');
    } else if (0 < n && n <= 21) {
        out = mant.substr(0, static_cast<size_t>(n)) + "." + mant.substr(static_cast<size_t>(n));
    } else if (-6 < n && n <= 0) {
        out = "0." + std::string(static_cast<size_t>(-n), '0') + mant;
    } else {
        const int e = n - 1;
        out = mant.substr(0, 1);
        if (k > 1) out += "." + mant.substr(1);
        out += e >= 0 ? "e+" : "e-";
        out += std::to_string(std::abs(e));
    }
    return utf16(out);
}

Value Runtime::toPrimitive(const Value& v, const char* hint) {
    if (!v.isObject()) return v;
    // Symbol.toPrimitive, then valueOf/toString in the hint's order.
    const Value exotic = get(v, PropertyKey(sym_to_primitive));
    if (!exotic.isNullish()) {
        if (!isCallable(exotic)) throwError("TypeError", "Symbol.toPrimitive isn't a function");
        const Value h = Value::string(utf16(hint));
        const Value r = call(exotic, v, std::span<const Value>(&h, 1));
        if (r.isObject()) throwError("TypeError", "Symbol.toPrimitive returned an object");
        return r;
    }
    const bool string_first = std::strcmp(hint, "string") == 0;
    for (int pass = 0; pass < 2; ++pass) {
        const char16_t* name = (pass == 0) == string_first ? u"toString" : u"valueOf";
        const Value fn = get(v, name);
        if (isCallable(fn)) {
            const Value r = call(fn, v, {});
            if (!r.isObject()) return r;
        }
    }
    throwError("TypeError", "can't convert an object to a primitive value");
}

double Runtime::toNumber(const Value& v) {
    switch (v.type()) {
        case Value::Type::Number: return v.asNumber();
        case Value::Type::Undefined: return std::nan("");
        case Value::Type::Null: return 0;
        case Value::Type::Boolean: return v.asBoolean() ? 1 : 0;
        case Value::Type::String: return stringToNumber(v.asString());
        case Value::Type::Symbol: throwError("TypeError", "can't convert a symbol to a number");
        case Value::Type::BigInt: throwError("TypeError", "can't convert a BigInt to a number (use Number())");
        case Value::Type::Object: return toNumber(toPrimitive(v, "number"));
        default: return std::nan("");
    }
}

double Runtime::toIntegerOrInfinity(const Value& v) {
    const double d = toNumber(v);
    if (std::isnan(d) || d == 0) return 0;
    if (std::isinf(d)) return d;
    return std::trunc(d);
}

int32_t Runtime::toInt32(const Value& v) { return static_cast<int32_t>(toUint32(v)); }

uint32_t Runtime::toUint32(const Value& v) {
    // A number that fits a 64-bit integer wraps to 32 bits as the spec's modulo does.
    if (v.isNumber()) {
        const double n = v.asNumber();
        if (n > -9.2e18 && n < 9.2e18) return static_cast<uint32_t>(static_cast<int64_t>(n));
    }
    const double d = toNumber(v);
    if (std::isnan(d) || std::isinf(d) || d == 0) return 0;
    const double m = std::fmod(std::trunc(d), 4294967296.0);
    return static_cast<uint32_t>(static_cast<int64_t>(m < 0 ? m + 4294967296.0 : m));
}

JSString Runtime::toString(const Value& v) {
    switch (v.type()) {
        case Value::Type::String: return v.stringRef();
        case Value::Type::Number: return JSString::make(numberToString(v.asNumber()));
        case Value::Type::Undefined: return JSString::make(u"undefined");
        case Value::Type::Null: return JSString::make(u"null");
        case Value::Type::Boolean: return JSString::make(v.asBoolean() ? u"true" : u"false");
        case Value::Type::Symbol: throwError("TypeError", "can't convert a symbol to a string");
        case Value::Type::BigInt: return JSString::make(bigint::toString(bigint::decode(v.bigintDigits())));
        case Value::Type::Object: return toString(toPrimitive(v, "string"));
        default: return JSString::make();
    }
}

Object* Runtime::toObject(const Value& v) {
    switch (v.type()) {
        case Value::Type::Object: return v.asObject();
        case Value::Type::String: { Object* o = allocate<Object>(string_prototype, ObjectClass::String); o->primitive = v; return o; }
        case Value::Type::Number: { Object* o = allocate<Object>(number_prototype, ObjectClass::Number); o->primitive = v; return o; }
        case Value::Type::Boolean: { Object* o = allocate<Object>(boolean_prototype, ObjectClass::Boolean); o->primitive = v; return o; }
        case Value::Type::Symbol: { Object* o = allocate<Object>(symbol_prototype, ObjectClass::Symbol); o->primitive = v; return o; }
        case Value::Type::BigInt: { Object* o = allocate<Object>(bigint_prototype, ObjectClass::BigInt); o->primitive = v; return o; }
        default: throwError("TypeError", std::string("can't convert ") + (v.isNull() ? "null" : "undefined") + " to an object");
    }
}

PropertyKey Runtime::toPropertyKey(const Value& v) {
    if (v.isSymbol()) return PropertyKey(v.asSymbol());
    if (v.isNumber()) {
        const double d = v.asNumber();
        if (d >= 0 && d < 4294967295.0 && d == std::floor(d)) return PropertyKey(indexKey(static_cast<uint64_t>(d)));
    }
    if (v.isString()) return PropertyKey(v.stringRef());
    const Value p = toPrimitive(v, "string");
    if (p.isSymbol()) return PropertyKey(p.asSymbol());
    return PropertyKey(toString(p));
}

bool Runtime::strictEquals(const Value& a, const Value& b) {
    if (a.type() != b.type()) return false;
    switch (a.type()) {
        case Value::Type::Undefined: case Value::Type::Null: return true;
        case Value::Type::Number: return a.asNumber() == b.asNumber();
        case Value::Type::String: return a.asString() == b.asString();
        case Value::Type::Boolean: return a.asBoolean() == b.asBoolean();
        case Value::Type::Object: return a.asObject() == b.asObject();
        case Value::Type::Symbol: return a.asSymbol() == b.asSymbol();
        case Value::Type::BigInt: return a.bigintDigits() == b.bigintDigits();   // the encoding is canonical
        default: return false;
    }
}

bool Runtime::sameValueZero(const Value& a, const Value& b) {
    if (a.isNumber() && b.isNumber() && std::isnan(a.asNumber()) && std::isnan(b.asNumber())) return true;
    return strictEquals(a, b);
}

bool Runtime::sameValue(const Value& a, const Value& b) {
    if (a.isNumber() && b.isNumber()) {
        const double x = a.asNumber(), y = b.asNumber();
        if (std::isnan(x) && std::isnan(y)) return true;
        if (x == 0 && y == 0) return std::signbit(x) == std::signbit(y);
        return x == y;
    }
    return strictEquals(a, b);
}

bool Runtime::looseEquals(const Value& a, const Value& b) {
    if (a.type() == b.type()) return strictEquals(a, b);
    if (a.isNullish() && b.isNullish()) return true;
    if ((a.isNullish() && b.isObject() && b.asObject()->html_dda) || (b.isNullish() && a.isObject() && a.asObject()->html_dda)) return true;
    if (a.isNullish() || b.isNullish()) return false;
    if (a.isBigInt() || b.isBigInt()) {
        // A BigInt equals a number of the same value, a string that parses to it.
        const Value& big = a.isBigInt() ? a : b;
        const Value& other = a.isBigInt() ? b : a;
        const bigint::Big x = bigint::decode(big.bigintDigits());
        if (other.isNumber()) return bigint::compareWithDouble(x, other.asNumber()) == 0;
        if (other.isString()) {
            const auto y = bigint::parse(other.asString());
            return y && bigint::compare(x, *y) == 0;
        }
        if (other.isBoolean()) return bigint::compare(x, bigint::fromInt64(other.asBoolean() ? 1 : 0)) == 0;
        if (other.isObject()) return looseEquals(big, toPrimitive(other));
        return false;
    }
    if (a.isNumber() && b.isString()) return a.asNumber() == stringToNumber(b.asString());
    if (a.isString() && b.isNumber()) return stringToNumber(a.asString()) == b.asNumber();
    if (a.isBoolean()) return looseEquals(Value::number(a.asBoolean() ? 1 : 0), b);
    if (b.isBoolean()) return looseEquals(a, Value::number(b.asBoolean() ? 1 : 0));
    if ((a.isNumber() || a.isString() || a.isSymbol()) && b.isObject()) return looseEquals(a, toPrimitive(b));
    if (a.isObject() && (b.isNumber() || b.isString() || b.isSymbol())) return looseEquals(toPrimitive(a), b);
    return false;
}

Value Runtime::typeOf(const Value& v) {
    static constexpr const char16_t* kNames[] = {u"undefined", u"object", u"boolean", u"number", u"string", u"symbol", u"bigint", u"function"};
    size_t i = 0;
    switch (v.type()) {
        case Value::Type::Null: i = 1; break;
        case Value::Type::Boolean: i = 2; break;
        case Value::Type::Number: i = 3; break;
        case Value::Type::String: i = 4; break;
        case Value::Type::Symbol: i = 5; break;
        case Value::Type::BigInt: i = 6; break;
        case Value::Type::Object: i = v.asObject()->html_dda ? 0 : isCallable(v) ? 7 : 1; break;
        default: break;
    }
    Value& name = typeof_names[i];
    if (!name.isString()) name = Value::string(kNames[i]);
    return name;
}

// ── Calls ──

namespace {
// A call's function, this and arguments, as roots while it runs: they may live in a
// caller's heap buffer (an argument list, a bound function's), where the collector
// can't see them.
struct CallRootsScope {
    Runtime& rt;
    CallRootsScope(Runtime& r, const Value* fn, const Value* self, std::span<const Value> args) : rt(r) {
        rt.call_roots.push_back({fn, self, args.data(), args.size()});
    }
    ~CallRootsScope() { rt.call_roots.pop_back(); }
    CallRootsScope(const CallRootsScope&) = delete;
    CallRootsScope& operator=(const CallRootsScope&) = delete;
};
}  // namespace

Value Runtime::call(const Value& fnv, const Value& this_value, std::span<const Value> args) {
    if (!current_co && !onEngineStack()) {
        // In from outside: onto the engine's stack.
        Value result;
        runOnEngineStack([&] { result = call(fnv, this_value, args); });
        return result;
    }
    if (!isCallable(fnv)) throwError("TypeError", "not a function");
    Object* f = fnv.asObject();
    if (call_depth >= kMaxCallDepth || stackTooDeep(*this, static_cast<char*>(__builtin_frame_address(0))))
        throwError("RangeError", "too much recursion");
    ++call_depth;
    struct Down { size_t& d; ~Down() { --d; } } down{call_depth};
    CallRootsScope roots(*this, &fnv, &this_value, args);
    step();
    if (f->bound()) {
        std::vector<Value> all = f->bound()->args;
        all.insert(all.end(), args.begin(), args.end());
        return call(Value::object(f->bound()->target), f->bound()->this_value, all);
    }
    if (f->cls == ObjectClass::Proxy) {
        NoGc no_gc(*this);
        return proxyCall(*this, f, this_value, args);
    }
    if (f->native) {
        // Called, not constructed: even inside a constructor's callback (a Promise
        // executor calling String()), construct_target must not say otherwise.
        struct Plain {
            Object*& t;
            Object* saved;
            explicit Plain(Object*& target) : t(target), saved(target) { t = nullptr; }
            ~Plain() { t = saved; }
        } plain{construct_target};
        if (f->gc_safe) return f->native(*this, this_value, args);
        NoGc no_gc(*this);
        return f->native(*this, this_value, args);
    }
    if (f->code) {
        if (f->class_constructor) throwError("TypeError", "a class constructor must be called with new");
        Interpreter interp(*this, f->code->program);
        return interp.callScript(f, this_value, args, nullptr);
    }
    throwError("TypeError", "not a function");
}

Value Runtime::construct(const Value& fnv, std::span<const Value> args, Object* new_target) {
    if (!current_co && !onEngineStack()) {
        Value result;
        runOnEngineStack([&] { result = construct(fnv, args, new_target); });
        return result;
    }
    if (!isConstructor(fnv)) throwError("TypeError", "not a constructor");
    Object* f = fnv.asObject();
    if (!new_target) new_target = f;
    if (call_depth >= kMaxCallDepth || stackTooDeep(*this, static_cast<char*>(__builtin_frame_address(0))))
        throwError("RangeError", "too much recursion");
    ++call_depth;
    struct Down { size_t& d; ~Down() { --d; } } down{call_depth};
    CallRootsScope roots(*this, &fnv, nullptr, args);
    step();
    if (f->bound()) {
        std::vector<Value> all = f->bound()->args;
        all.insert(all.end(), args.begin(), args.end());
        return construct(Value::object(f->bound()->target), all, new_target == f ? f->bound()->target : new_target);
    }
    if (f->cls == ObjectClass::Proxy) {
        NoGc no_gc(*this);
        return proxyConstruct(*this, f, args, new_target);
    }
    if (f->native) {
        NoGc no_gc(*this);
        // A built-in constructor knows it's constructing by construct_target.
        // Put back what it was after: constructors may be nested.
        struct Reset { Object*& t; Object* saved; ~Reset() { t = saved; } } reset{construct_target, construct_target};
        construct_target = new_target;
        return f->native(*this, Value::empty(), args);
    }
    Interpreter interp(*this, f->code->program);
    return interp.callScript(f, Value::undefined(), args, new_target);
}

// ── Iteration ──

Object* Runtime::createIterResult(const Value& value, bool done) {
    Object* r = newObject();
    put(r, u"value", value, kDefaultFlags);
    put(r, u"done", Value::boolean(done), kDefaultFlags);
    return r;
}

std::vector<Value> Runtime::iterateToList(const Value& iterable) {
    std::vector<Value> out;
    // Arrays with the ordinary iterator, and strings, directly.
    if (iterable.isString()) {
        const auto& s = iterable.asString();
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] >= 0xD800 && s[i] <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
                out.push_back(Value::string(std::u16string(s.substr(i, 2))));
                ++i;
            } else {
                out.push_back(Value::string(std::u16string(1, s[i])));
            }
        }
        return out;
    }
    const Value method = iterable.isNullish() ? Value::undefined() : get(iterable, PropertyKey(sym_iterator));
    if (!isCallable(method)) throwError("TypeError", "not iterable");
    if (iterable.isObject() && iterable.asObject()->cls == ObjectClass::Array && method.asObject() == array_values_) {
        for (const Value& v : iterable.asObject()->elements) out.push_back(v.isEmpty() ? Value::undefined() : v);
        return out;
    }
    const Value it = call(method, iterable, {});
    if (!it.isObject()) throwError("TypeError", "an iterator must be an object");
    const Value next = get(it, u"next");
    TempRoots roots(*this, out);   // the values so far, while next() runs
    while (true) {
        step();
        const Value r = call(next, it, {});
        if (!r.isObject()) throwError("TypeError", "an iterator result must be an object");
        if (toBoolean(get(r, u"done"))) break;
        out.push_back(get(r, u"value"));
        if (out.size() > 50'000'000) throwError("RangeError", "too many values");
    }
    return out;
}

void Runtime::iterate(const Value& iterable, const std::function<void(const Value&)>& each) {
    if (iterable.isString()) {
        for (const Value& v : iterateToList(iterable)) each(v);
        return;
    }
    if (iterable.isObject() && iterable.asObject()->cls == ObjectClass::Array &&
        get(iterable, PropertyKey(sym_iterator)).asObject() == array_values_) {
        // An ordinary array with its own iterator, read live as that iterator would:
        // `each` may change the array as it goes.
        Object* arr = iterable.asObject();
        for (size_t i = 0; i < arr->elements.size(); ++i) {
            step();
            const Value v = arr->elements[i].isEmpty() ? get(arr, PropertyKey(indexKey(i)), iterable) : arr->elements[i];
            each(v);
        }
        return;
    }
    const Value method = iterable.isNullish() ? Value::undefined() : get(iterable, PropertyKey(sym_iterator));
    if (!isCallable(method)) throwError("TypeError", "not iterable");
    const Value it = call(method, iterable, {});
    if (!it.isObject()) throwError("TypeError", "an iterator must be an object");
    const Value next = get(it, u"next");
    while (true) {
        step();
        const Value r = call(next, it, {});
        if (!r.isObject()) throwError("TypeError", "an iterator result must be an object");
        if (toBoolean(get(r, u"done"))) return;
        const Value v = get(r, u"value");
        try {
            each(v);
        } catch (const Thrown&) {
            // IteratorClose with a throw completion: whatever return() does, the
            // original exception is the one that goes on.
            try {
                const Value ret = get(it, u"return");
                if (isCallable(ret)) call(ret, it, {});
            } catch (const Thrown&) {
            }
            throw;
        }
    }
}

// ── Garbage collection ──

size_t Runtime::firstGc() {
    static const size_t first = [] {
        const char* n = std::getenv("XWEB_GC_FIRST");
        const size_t cells = n ? std::strtoul(n, nullptr, 10) : 0;
        return cells ? cells : size_t{1'000'000};
    }();
    return first;
}

void Runtime::collectGarbage(bool now) {
    // (All at once: the page may be going, and nothing of it to be drawn.)
    collect(false, !now);
    if (now) (void)freeDead(dead_.size());
}

void Runtime::collectMidScript() {
    if (!current_co && !onEngineStack()) return;   // only from the interpreter, on its stacks
    collect(true, true);
}

size_t Runtime::freeDead(size_t most) {
    for (size_t n = std::min(most, dead_.size()); n > 0; --n) {
        if (dead_.size() > 8) __builtin_prefetch(dead_[dead_.size() - 9]);
        Cell* c = dead_.back();
        dead_.pop_back();
        delete c;
    }
    if (dead_.empty()) std::vector<Cell*>().swap(dead_);
    return dead_.size();
}

void Runtime::collect(bool mid_script, bool breathes) {
    (void)freeDead(dead_.size());   // (few, if any: more are freed than are made)
    ++place_gen;
    // (Asked for with a script on the stack all the same: as one mid-script, for the embedder.)
    collecting_mid_script = mid_script || call_depth > 0 || !env_stack.empty();
    // XWEB_DEBUG_GC=1: each collection's heap before and after, the ArrayBuffer bytes
    // since the last, and its time (for telling what a page's memory is).
    static const bool debug = std::getenv("XWEB_DEBUG_GC") != nullptr;
    const auto began = std::chrono::steady_clock::now();
    const size_t cells_before = cells_.size(), external_before = external_since_gc_;
    struct Report {
        bool on;
        const Runtime& rt;
        size_t before, external;
        std::chrono::steady_clock::time_point began;
        std::chrono::steady_clock::time_point marked = began, weak = began, swept = began;   // when each part was done
        ~Report() {
            if (!on) return;
            const auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
            std::fprintf(stderr, "[gc]   marking %.1f ms, weak ones and coroutines %.1f ms, freeing %.1f ms\n", ms(began, marked), ms(marked, weak), ms(weak, swept));
            size_t live_external = 0;
            for (const Cell* c : rt.cells_)
                if (c->cell_kind == Cell::Kind::Object) {
                    const auto* o = static_cast<const Object*>(c);
                    if (o->cls == ObjectClass::ArrayBuffer && o->rareIf() && o->rareIf()->buffer) live_external += o->rareIf()->buffer->bytes.size();
                }
            std::fprintf(stderr, "[gc] %zu -> %zu cells, %zu MB of new buffers, %zu MB in live ones, %.1f ms\n", before, rt.cells_.size(), external >> 20,
                         live_external >> 20, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count());
        }
    } report{debug, *this, cells_before, external_before, began};
    std::vector<Cell*> todo;
    static const bool check = std::getenv("XWEB_GC_CHECK") != nullptr;
    std::unordered_set<const Cell*> known;
    if (check) {
        known.insert(cells_.begin(), cells_.end());
        known.insert(owned_stack.begin(), owned_stack.end());   // off the heap, but live
    }
    size_t checked = 0;
    const auto checkpoint = [&](const char* label) {
        if (!check) return;
        for (; checked < todo.size(); ++checked)
            if (!known.count(todo[checked])) std::fprintf(stderr, "[gc-root] bad cell %p from %s\n", static_cast<void*>(todo[checked]), label);
    };
    // Every cell by address, for the conservative scans of machine stacks.
    // (Those since the last collection sorted and merged in: the rest stay in order.)
    const std::vector<Cell*>& sorted = cells_;
    const auto sortCells = [&] {
        if (cells_sorted_ >= cells_.size()) return;
        const auto mid = cells_.begin() + static_cast<ptrdiff_t>(cells_sorted_);
        // (As numbers: sorted with no branch on each comparison, several times faster.)
        std::vector<uintptr_t> at(static_cast<size_t>(cells_.end() - mid));
        std::transform(mid, cells_.end(), at.begin(), [](Cell* c) { return reinterpret_cast<uintptr_t>(c); });
        std::sort(at.begin(), at.end());
        std::transform(at.begin(), at.end(), mid, [](uintptr_t a) { return reinterpret_cast<Cell*>(a); });
        std::inplace_merge(cells_.begin(), mid, cells_.end());
        cells_sorted_ = cells_.size();
    };
    const auto markWord = [&](uintptr_t w) {
        if (Value::boxedPointer(w)) w &= Value::kPayload;   // (a Value in a register or on the stack: its object's address)
        auto it = std::upper_bound(sorted.begin(), sorted.end(), w, [](uintptr_t x, Cell* c) { return x < reinterpret_cast<uintptr_t>(c); });
        if (it == sorted.begin()) return;
        Cell* c = *--it;
        if (w < reinterpret_cast<uintptr_t>(c) + c->cellSize()) todo.push_back(c);
    };
    if (mid_script) {
        // The running stacks first: if they aren't as expected, no collection.
        sortCells();
        if (!scanActiveStacks(*this, markWord)) {
            gc_next_ = gc_due_ = cells_.size() + gc_min_growth;
            return;
        }
        ++mid_script_collections;
    }
    const auto markValue = [&](const Value& v) {
        if (v.isObject() && v.asObject()) todo.push_back(v.asObject());
        else if (v.isSymbol()) todo.push_back(v.asSymbol());
    };
    const auto markCell = [&](Cell* c) {
        if (c) todo.push_back(c);
    };
    markCell(global_);
    markCell(global_env_);
    for (Env* e : env_stack) markCell(e);
    checkpoint("env_stack");
    for (const Value& v : extra_roots) markValue(v);
    checkpoint("extra_roots");
    if (host_roots) {
        std::vector<Value> host;
        host_roots(host);
        for (const Value& v : host) markValue(v);
    }
    checkpoint("host_roots");
    for (const CallRoots& r : call_roots) {
        if (r.fn) markValue(*r.fn);
        if (r.self) markValue(*r.self);
        for (size_t i = 0; i < r.count; ++i) markValue(r.args[i]);
    }
    checkpoint("call_roots");
    for (Env* e : owned_stack) markCell(e);
    checkpoint("owned_scopes");
    // The coroutines running now, each resumed by the next: their holders, what they
    // run, and the state they swapped out (their resumer's scopes and buffers).
    for (Coroutine* c = current_co; c; c = c->resumer) {
        markCell(c->holder);
        markCell(c->function);
        markCell(c->env);
        markCell(c->promise);
        markCell(c->on_fulfilled);
        markCell(c->on_rejected);
        markValue(c->transfer);
        for (Env* e : c->env_stack) markCell(e);
        for (const auto* list : c->temp_lists)
            for (const Value& v : *list) markValue(v);
    }
    checkpoint("coroutines");
    for (const auto* list : temp_lists)
        for (const Value& v : *list) markValue(v);
    checkpoint("temp_lists");
    for (const Job& j : jobs_) { markValue(j.a); markValue(j.b); markValue(j.c); }
    checkpoint("jobs");
    for (Object* p : pending_rejections) markCell(p);
    checkpoint("pending");
    for (auto& [site, strings] : template_objects) markCell(strings);
    checkpoint("templates");
    markModules(todo);
    checkpoint("modules");
    for (Object* o : {object_prototype, function_prototype, array_prototype, string_prototype, number_prototype, boolean_prototype,
                      symbol_prototype, error_prototype, iterator_prototype, array_iterator_prototype, map_prototype, set_prototype, array_values_,
                      regexp_prototype, regexp_string_iterator_prototype, regexp_exec, regexp_constructor, promise_prototype,
                      promise_constructor, promise_then, eval_function, array_buffer_prototype, typed_array_prototype, data_view_prototype, generator_prototype, async_generator_prototype, async_iterator_prototype,
                      generator_function_prototype, async_function_prototype, async_generator_function_prototype,
                      async_from_sync_iterator_prototype, array_constructor, array_species_getter})
        markCell(o);
    for (auto& [k, o] : error_prototypes) markCell(o);
    for (Object* c : typed_array_constructors) markCell(c);
    for (Symbol* s : {sym_is_concat_spreadable, sym_iterator, sym_to_primitive, sym_to_string_tag, sym_has_instance, sym_match, sym_match_all, sym_replace,
                      sym_search, sym_split, sym_species, sym_async_iterator})
        markCell(s);
    for (auto& [k, s] : symbol_registry) markCell(s);
    checkpoint("registry");
    // Suspended coroutines' stacks are scanned for anything that looks like a cell.
    std::vector<Object*> weak_collections, weak_refs;
    const auto markCoroutine = [&](Coroutine& co) {
        markCell(co.function);
        markCell(co.env);
        markCell(co.promise);
        markCell(co.on_fulfilled);
        markCell(co.on_rejected);
        markValue(co.transfer);
        markValue(co.vm_this);
        for (const Value& v : co.vm_args) markValue(v);
        for (const AsyncGenRequest& r : co.requests) { markValue(r.value); markCell(r.promise); }
        if (co.state != CoState::Suspended) return;
        for (Env* e : co.env_stack) markCell(e);
        for (const auto* list : co.temp_lists)
            for (const Value& v : *list) markValue(v);
        sortCells();
        scanCoroutineStack(co, markWord);
        if (co.module) markModule(co.module, todo);
    };
    const char* from = "root";
    const Cell* from_cell = nullptr;
    // Each waits a few turns between being taken and looked at, the memory fetched meanwhile:
    // on a heap of a million, nearly every cell is out of the processor's caches.
    constexpr size_t kAhead = 16;
    // A playing video's next picture is shown meanwhile. (A page with a million cells held
    // its video up for 150 ms.) That draws what's laid out already, and runs no script.
    using Clock = std::chrono::steady_clock;
    Clock::time_point breathed = Clock::now();
    size_t looked_at = 0;
    const auto breathe = [&] {
        if (!breathes || !on_collecting || Clock::now() - breathed < std::chrono::milliseconds(8)) return;
        // (Nothing should be made in it. Were it, no collection starts inside this one, and
        // what's new is kept, with all it holds.)
        const size_t had = cells_.size();
        ++gc_inhibit;
        on_collecting();
        --gc_inhibit;
        if (cells_.size() > had) {
            if (check) std::fprintf(stderr, "[gc-check] %zu cells made in a collection\n", cells_.size() - had);
            if (check) known.insert(cells_.begin() + static_cast<ptrdiff_t>(had), cells_.end());
            todo.insert(todo.end(), cells_.begin() + static_cast<ptrdiff_t>(had), cells_.end());
        }
        breathed = Clock::now();
    };
    const auto drain = [&] {
    std::array<Cell*, kAhead> ahead{};
    size_t at = 0, waiting = 0;
    while (!todo.empty() || waiting) {
        Cell* next = nullptr;
        if (!todo.empty()) {
            next = todo.back();
            todo.pop_back();
            ++waiting;
            __builtin_prefetch(next, 1);
            __builtin_prefetch(reinterpret_cast<const char*>(next) + 64);
            __builtin_prefetch(reinterpret_cast<const char*>(next) + 128);
        }
        Cell* c = std::exchange(ahead[at], next);
        at = (at + 1) % kAhead;
        if (!c) continue;
        if ((++looked_at & 0x7FF) == 0) breathe();
        --waiting;
        if (check && !known.count(c)) {
            std::string what;
            if (auto* e = dynamic_cast<Env*>(const_cast<Cell*>(from_cell))) {
                if (e->outer == c) what += " outer";
                if (e->function == c) what += " function";
                if (e->home == c) what += " home";
                if (e->new_target == c) what += " new_target";
                if (e->this_value.isObject() && e->this_value.asObject() == c) what += " this";
                if (e->global_object == c) what += " global";
                if (e->with_object == c) what += " with";
                for (auto& en : e->vars) {
                    if (en.second.value.isObject() && en.second.value.asObject() == c) what += " var=" + utf8(en.first);
                    if (en.second.import_env == c) what += " import_env=" + utf8(en.first);
                }
                what += " vars=" + std::to_string(e->vars.size()) + (e->is_function ? " fn" : "") + (e->field_init ? " field" : "");
            }
            if (const auto* o = dynamic_cast<const Object*>(from_cell)) {
                if (o->code && o->code->closure == c) what += " closure";
                if (o->code && o->code->home == c) what += " codehome";
                if (o->bound() && o->bound()->target == c) what += " bound_target";
                if (o->target == c) what += " target";
                for (const auto& k : o->ownKeys())
                    if (const Property* p = o->own(k); p && (p->getter == c || p->setter == c)) what += " accessor=" + utf8(k.isSymbol() ? std::u16string(u"<sym>") : k.name.get());
                what = " cls=" + std::to_string(static_cast<int>(o->cls)) + " host_kind=" + std::to_string(static_cast<int>(o->host_kind)) +
                       " keys=" + std::to_string(o->ownKeys().size()) + " elements=" + std::to_string(o->elements.size()) +
                       " slots=" + std::to_string(o->slots.size()) + " entries=" + std::to_string(o->rareIf() ? o->rareIf()->entries.size() : 0);
                for (const auto& k : o->ownKeys()) {
                    if (const Property* p = o->own(k); p && p->value.isObject() && p->value.asObject() == c) what += " key=" + utf8(k.isSymbol() ? std::u16string(u"<sym>") : k.name.get());
                }
                for (size_t i = 0; i < o->elements.size(); ++i)
                    if (o->elements[i].isObject() && o->elements[i].asObject() == c) { what += " element=" + std::to_string(i); break; }
                for (size_t i = 0; i < o->slots.size(); ++i)
                    if (o->slots[i].isObject() && o->slots[i].asObject() == c) { what += " slot=" + std::to_string(i); break; }
                if (o->rareIf())
                for (const auto& [k, v] : o->rareIf()->entries)
                    if ((v.isObject() && v.asObject() == c) || (k.isObject() && k.asObject() == c)) { what += " entry"; break; }
                if (o->prototype == c) what += " proto";
                if (const Property* n = o->own(PropertyKey(u"name")); n && n->value.isString()) what += " name=" + utf8(n->value.asString());
            }
            std::fprintf(stderr, "[gc-check] not a cell: %p (pushed while marking %s %p%s)\n", static_cast<void*>(c), from, static_cast<const void*>(from_cell), what.c_str());
            continue;
        }
        if (check) { from_cell = c; from = dynamic_cast<Env*>(c) ? "env" : dynamic_cast<Object*>(c) ? "object" : "cell"; }
        if (c->marked) continue;
        c->marked = true;
        if (c->cell_kind == Cell::Kind::Env) {
            auto* e = static_cast<Env*>(c);
            markCell(e->outer);
            for (auto& en : e->vars) markValue(en.second.value);
            markValue(e->this_value);
            markCell(e->function);
            markCell(e->home);
            markCell(e->new_target);
            markCell(e->global_object);
            markCell(e->with_object);
            for (auto& en : e->vars) markCell(en.second.import_env);
        } else if (c->cell_kind == Cell::Kind::Object) {
            auto* o = static_cast<Object*>(c);
            markCell(o->prototype);
            if (const Shape* sh = o->shape(); sh && !sh->symbolKeys()) {
                // (Its values alone: listing a shape's keys makes it build its index, which
                // most never otherwise need.)
                for (size_t i = 0, n = o->shapedCount(); i < n; ++i) {
                    const Property& p = o->slot(i);
                    markValue(p.value);
                    markCell(p.getter);
                    markCell(p.setter);
                }
            } else {
                o->forEachOwn([&](const PropertyKey& k, const Property& p) {
                    if (k.symbol) markCell(k.symbol);
                    markValue(p.value);
                    markCell(p.getter);
                    markCell(p.setter);
                });
            }
            for (const Value& v : o->elements) markValue(v);
            if (o->bound()) {
                markCell(o->bound()->target);
                markValue(o->bound()->this_value);
                for (const Value& v : o->bound()->args) markValue(v);
            }
            if (o->cls == ObjectClass::WeakMap || o->cls == ObjectClass::WeakSet) {
                // Its entries live only as long as their keys (one with none has no rare part).
                if (o->rareIf()) weak_collections.push_back(o);
            } else if (o->cls == ObjectClass::WeakRef) {
                weak_refs.push_back(o);
            } else {
                markValue(o->primitive);
                if (const Object::Rare* r = o->rareIf())
                    for (auto& [k, v] : r->entries) { markValue(k); markValue(v); }
            }
            markCell(o->target);
            for (const Value& v : o->slots) markValue(v);
            if (o->code) {
                markCell(o->code->closure);
                markCell(o->code->home);
                markCell(o->code->class_fields_home);
            }
            if (o->co) markCoroutine(*o->co);
        }
    }
    };
    drain();
    if (debug) report.marked = std::chrono::steady_clock::now();
    // Ephemerons: a weak collection's value is live when its key is, which can make
    // more keys live; round again until nothing changes.
    const auto reached = [](const Value& v) {
        if (v.isObject()) return v.asObject()->marked;
        if (v.isSymbol()) return v.asSymbol()->marked;
        return true;
    };
    for (bool changed = true; changed;) {
        changed = false;
        if (!collecting_mid_script && host_ties) {
            std::vector<Value> more;
            host_ties(more);
            for (const Value& v : more) {
                if (reached(v)) continue;
                markValue(v);
                changed = true;
            }
            drain();
        }
        for (size_t i = 0; i < weak_collections.size(); ++i) {
            for (const auto& [k, v] : weak_collections[i]->rareIf()->entries) {
                if (k.isEmpty() || !reached(k) || reached(v)) continue;
                markValue(v);
                changed = true;
            }
        }
        drain();
    }
    for (Object* m : weak_collections) {
        Object::Rare& r = *m->rareIf();
        // (Most lose nothing: then they, and their index, stay as they are.)
        if (std::all_of(r.entries.begin(), r.entries.end(), [&](const auto& e) { return !e.first.isEmpty() && reached(e.first); })) continue;
        std::vector<std::pair<Value, Value>> kept;
        for (auto& e : r.entries)
            if (!e.first.isEmpty() && reached(e.first)) kept.push_back(std::move(e));
        r.entries = std::move(kept);
        r.index.clear();
        for (size_t i = 0; i < r.entries.size(); ++i) r.index.emplace(r.entries[i].first, i);
    }
    for (Object* r : weak_refs)
        if (!reached(r->primitive)) r->primitive = Value::undefined();
    // Coroutines nothing reaches unwind now, before what their frames refer to goes.
    // Unwinding runs no JavaScript and makes nothing new.
    for (size_t i = 0; i < co_holders_.size(); ++i) {
        Object* o = co_holders_[i];
        if (!o->marked && o->co && o->co->state == CoState::Suspended) unwindCoroutine(*o->co);
    }
    std::erase_if(co_holders_, [](const Object* o) { return !o->marked; });
    if (!collecting_mid_script && host_sweep) host_sweep();
    if (debug) report.weak = std::chrono::steady_clock::now();
    breathe();
    drain();
    std::vector<Cell*> live;
    live.reserve(cells_.size());
    size_t sorted_kept = 0;
    // (At once, for finding uses of what's been freed.)
    static const bool at_once = check || std::getenv("XWEB_GC_STRESS") != nullptr;
    for (size_t i = 0; i < cells_.size(); ++i) {
        if (i + 16 < cells_.size()) __builtin_prefetch(cells_[i + 16], 1);
        Cell* c = cells_[i];
        // Mid-script, symbols stay: one may be in use as a key in a C++ list (an object's
        // keys being walked) that no root reaches. They're small; the next collection
        // between tasks frees them.
        if (c->marked || (mid_script && c->cell_kind == Cell::Kind::Symbol)) {
            c->marked = false;
            live.push_back(c);
            if (i < cells_sorted_) ++sorted_kept;
        } else if (at_once) {
            delete c;
        } else {
            dead_.push_back(c);
        }
    }
    cells_.swap(live);
    cells_sorted_ = sorted_kept;
    if (debug) report.swept = std::chrono::steady_clock::now();
    // The scopes calls keep off the heap aren't swept, so their marks are cleared here.
    for (Env* e : owned_stack) e->marked = false;
    allocations_ = cells_.size();
    live_after_gc_ = cells_.size();
    gc_next_ = gc_due_ = std::max(cells_.size() * 2, cells_.size() + gc_min_growth);
    external_since_gc_ = 0;
}

// ── Evaluating scripts ────────────────────────────────────────────────────────

Runtime::Result Runtime::evaluate(std::string_view source, std::string_view name, bool want_value) {
    return evaluateScript(source, name, want_value, nullptr);
}

Runtime::Result Runtime::evaluateIn(std::string_view source, std::string_view name, Object* scope, bool want_value) {
    return evaluateScript(source, name, want_value, scope);
}

Runtime::Result Runtime::evaluateScript(std::string_view source, std::string_view name, bool want_value, Object* scope) {
    if (!current_co && !onEngineStack()) {
        Result result;
        runOnEngineStack([&] { result = evaluateScript(source, name, want_value, scope); });
        return result;
    }
    struct WantValue {
        bool& flag;
        bool saved;
        ~WantValue() { flag = saved; }
    } want{want_completion, want_completion};
    want_completion = want_value;
    Result result;
    std::string error;
    std::shared_ptr<Program> prog(takeParsed(source, false).release());
    if (!prog) prog.reset(parse(utf16(source), error).release());
    if (!prog) {
        result.error = error;
        (void)name;
        return result;
    }
    // Nested (a script run from an event a script dispatched): the outer one's state stays.
    const size_t saved_envs = env_stack.size(), saved_calls = call_depth, saved_eval = eval_depth;
    if (saved_envs == 0 && saved_calls == 0) steps_ = 0;
    prog->url = std::string(name);
    programs_.push_back(prog);
    try {
        Interpreter interp(*this, prog);
        if (scope) {
            // Its names through `scope` (as a with statement's), its declarations on it,
            // its let and const in a scope of their own.
            Env* over = allocate<Env>(global_env_);
            over->with_object = scope;
            env_stack.push_back(over);   // (kept through what's allocated next; dropped below)
            Env* lex = allocate<Env>(over);
            result.value = interp.runEval(lex, nullptr, scope, prog->top->strict);
        } else {
            result.value = interp.runScript(global_env_);
        }
        result.ok = true;
    } catch (const Thrown& t) {
        try {
            // An error as itself; anything else as what's in it.
            result.error = t.value.isObject() && t.value.asObject()->cls == ObjectClass::Error ? describe(*this, t.value)
                                                                                                : "Uncaught " + describeValue(*this, t.value);
            result.where = describeWhere(*this, t.value);
            result.thrown = t.value;
        } catch (...) {
            result.error = "Uncaught exception";
        }
    } catch (const Terminated& t) {
        result.error = "Stopped: " + t.why;
    } catch (const std::bad_alloc&) {
        // A script that asks for more memory than there is stops; the page goes on.
        result.error = "Stopped: out of memory";
    }
    env_stack.resize(saved_envs);
    call_depth = saved_calls;
    eval_depth = saved_eval;
    return result;
}

std::string describe(Runtime& rt, const Value& thrown) {
    if (thrown.isObject() && thrown.asObject()->cls == ObjectClass::Error) {
        const Value name = rt.get(thrown, u"name");
        const Value msg = rt.get(thrown, u"message");
        std::string out = name.isString() ? utf8(name.asString()) : "Error";
        if (msg.isString() && !msg.asString().empty()) out += ": " + utf8(msg.asString());
        return out;
    }
    if (thrown.isSymbol()) return "Uncaught symbol";
    return "Uncaught " + utf8(*rt.toString(thrown));
}

std::string describeWhere(Runtime& rt, const Value& thrown) {
    if (!thrown.isObject() || thrown.asObject()->cls != ObjectClass::Error) return {};
    const Property* p = thrown.asObject()->own(PropertyKey(u"stack"));
    if (!p || (p->flags & kAccessor) || !p->value.isString()) return {};
    const std::u16string& stack = p->value.asString();
    // (Where the page's own script was: not in what's between it and the engine.)
    size_t at = stack.find(u"\n    at ");
    if (at == std::u16string::npos) return {};
    for (size_t next = at; next != std::u16string::npos; next = stack.find(u"\n    at ", next + 1))
        if (stack.substr(next, stack.find(u'\n', next + 1) - next).find(u"prelude:") == std::u16string::npos) {
            at = next;
            break;
        }
    const size_t from = at + 8, to = stack.find(u'\n', from);
    std::string where = utf8(stack.substr(from, to == std::u16string::npos ? std::u16string::npos : to - from));
    // "name (url:line:col)": the place.
    if (where.ends_with(")"))
        if (const size_t open = where.rfind(" ("); open != std::string::npos) where = where.substr(open + 2, where.size() - open - 3);
    if (where.size() > 2 && where.ends_with(":1")) where.resize(where.size() - 2);   // no column known
    return " (" + where + ")";
}

std::string describeValue(Runtime& rt, const Value& thrown) {
    if (thrown.isObject() && thrown.asObject()->cls == ObjectClass::Error) return describe(rt, thrown);
    if (thrown.isSymbol()) return "Symbol()";
    if (!thrown.isObject()) return utf8(*rt.toString(thrown));
    Object* o = thrown.asObject();
    if (o->code || o->cls == ObjectClass::Proxy) return utf8(*rt.toString(thrown));
    // One that says what it is (its own toString): that.
    const std::string as_string = utf8(*rt.toString(thrown));
    if (as_string != "[object Object]") return as_string;
    // An error-like object (DOMException, a library's own): its name and message.
    const Value msg = rt.get(thrown, u"message");
    if (msg.isString()) {
        const Value name = rt.get(thrown, u"name");
        return (name.isString() && !name.asString().empty() ? utf8(name.asString()) : std::string("Error")) + ": " + utf8(msg.asString());
    }
    // A plain object: a few of its own properties.
    std::string out = "{";
    int shown = 0;
    for (const PropertyKey& key : rt.ownPropertyKeys(o)) {
        if (key.isSymbol()) continue;
        if (shown == 4) { out += ", …"; break; }
        const Value v = rt.get(thrown, key);
        std::string text;
        if (v.isString()) text = "\"" + utf8(v.asString()).substr(0, 60) + "\"";
        else if (v.isObject()) text = v.asObject()->code ? "ƒ" : (v.asObject()->cls == ObjectClass::Array ? "[…]" : "{…}");
        else if (v.isSymbol()) text = "Symbol()";
        else text = utf8(*rt.toString(v));
        out += (shown ? ", " : "") + utf8(key.name) + ": " + text;
        ++shown;
    }
    return out + "}";
}

// ── The interpreter proper ────────────────────────────────────────────────────

Object* Interpreter::makeFunction(FunctionInfo* info, Env* env, Object* home) {
    Object* f = rt_.allocate<Object>(rt_.function_prototype, ObjectClass::Function);
    f->code = std::make_shared<FunctionData>();
    f->code->info = info;
    f->code->closure = env;
    f->code->home = home;
    f->code->program = prog_;
    f->constructor = !info->arrow && !info->is_method && !info->is_async && !info->is_generator;
    if (info->is_generator) f->prototype = info->is_async ? rt_.async_generator_function_prototype : rt_.generator_function_prototype;
    else if (info->is_async) f->prototype = rt_.async_function_prototype;
    f->ownPropertiesLater(rt_);
    return f;
}

bool Object::isFunctionsOwn(const PropertyKey& key) noexcept {
    if (key.isSymbol()) return false;
    const std::u16string& n = key.name;
    switch (n.size()) {
        case 4: return n == u"name";
        case 6: return n == u"length" || n == u"caller";
        case 9: return n == u"prototype" || n == u"arguments";
        default: return false;
    }
}

void Object::makeOwn() const {
    auto* f = const_cast<Object*>(this);
    Runtime& rt = *f->later_;
    f->later_ = nullptr;
    FunctionInfo* info = f->code->info;
    thread_local static const PropertyKey k_length(u"length"), k_name(u"name"), k_caller(u"caller"), k_arguments(u"arguments"),
        k_prototype(u"prototype"), k_constructor(u"constructor");
    const bool sloppy_own = !info->strict && !info->arrow && !info->is_method && !info->is_async && !info->is_generator;
    f->reserveProps(2 + (sloppy_own ? 2 : 0) + (f->constructor || info->is_generator ? 1 : 0));
    f->defineNew(k_length, {Value::number(info->length), nullptr, nullptr, kConfigurable});
    if (!info->name_value) info->name_value = JSString::make(info->name);
    f->defineNew(k_name, {Value::string(info->name_value), nullptr, nullptr, kConfigurable});
    // A sloppy function's own caller and arguments: null, as browsers have them.
    if (sloppy_own) {
        f->defineNew(k_arguments, {Value::null(), nullptr, nullptr, 0});
        f->defineNew(k_caller, {Value::null(), nullptr, nullptr, 0});
    }
    if (f->constructor) {
        Object* proto = rt.newObject();
        proto->reserveProps(1);
        proto->defineNew(k_constructor, {Value::object(f), nullptr, nullptr, kWritable | kConfigurable});
        f->defineNew(k_prototype, {Value::object(proto), nullptr, nullptr, kWritable});
    } else if (info->is_generator) {
        Object* proto = rt.newObject(info->is_async ? rt.async_generator_prototype : rt.generator_prototype);
        f->defineNew(k_prototype, {Value::object(proto), nullptr, nullptr, kWritable});
    }
}

// ── Iteration ──

namespace {

// An abrupt completion caught on its way out, to be rethrown after cleanup (closing an
// iterator, a finally block) that must not run inside a C++ catch handler: a coroutine
// can't be suspended while one of its frames is handling an exception.
struct Abrupt {
    uint8_t kind = 0;   // 1 thrown, 2 a generator's return
    Value value;
    explicit operator bool() const { return kind != 0; }
    [[noreturn]] void rethrow() const {
        if (kind == 1) throw Thrown{value};
        throw GeneratorReturn{value};
    }
};

}  // namespace

#define FBX_CATCH_ABRUPT(a)                                         \
    catch (const Thrown& thrown_) { (a).kind = 1; (a).value = thrown_.value; } \
    catch (const GeneratorReturn& ret_) { (a).kind = 2; (a).value = ret_.value; }

Interpreter::IterRec Interpreter::getIterator(const Value& v, bool async) {
    IterRec it;
    it.async = async;
    if (async) {
        const Value m = v.isNullish() ? Value::undefined() : rt_.get(v, PropertyKey(rt_.sym_async_iterator));
        if (!m.isNullish()) {
            if (!rt_.isCallable(m)) rt_.throwError("TypeError", "Symbol.asyncIterator isn't a function");
            it.iterator = rt_.call(m, v, {});
            if (!it.iterator.isObject()) rt_.throwError("TypeError", "an async iterator must be an object");
            it.next = rt_.get(it.iterator, u"next");
            return it;
        }
        it.async = false;
        it.sync_wrapped = true;
    }
    if (v.isString()) {
        // Strings by code point, unless String.prototype[Symbol.iterator] was replaced.
        const Value m = rt_.get(Value::object(rt_.string_prototype), PropertyKey(rt_.sym_iterator));
        if (m.isObject() && m.asObject()->native && m.asObject()->own(u"name") &&
            m.asObject()->own(u"name")->value.isString() && m.asObject()->own(u"name")->value.asString() == u"[Symbol.iterator]") {
            it.string = v;
            return it;
        }
    }
    const Value m = v.isNullish() ? Value::undefined() : rt_.get(v, PropertyKey(rt_.sym_iterator));
    if (!rt_.isCallable(m)) rt_.throwError("TypeError", "not iterable");
    if (v.isObject() && v.asObject()->cls == ObjectClass::Array && m.asObject() == rt_.array_values_) {
        it.array = v.asObject();
        return it;
    }
    it.iterator = rt_.call(m, v, {});
    if (!it.iterator.isObject()) rt_.throwError("TypeError", "an iterator must be an object");
    it.next = rt_.get(it.iterator, u"next");
    return it;
}

// The next value, or false at the end. A failure in next() leaves it done (not closed).
bool Interpreter::iterStep(IterRec& it, Value& out) {
    if (it.done) return false;
    rt_.step();
    if (it.array) {
        if (it.index >= it.array->elements.size()) {
            it.done = true;
            return false;
        }
        const Value& e = it.array->elements[it.index++];
        out = e.isEmpty() ? Value::undefined() : e;
        if (it.sync_wrapped) out = awaitValue(rt_, out);
        return true;
    }
    if (it.string.isString()) {
        const auto& str = it.string.asString();
        if (it.index >= str.size()) {
            it.done = true;
            return false;
        }
        size_t n = 1;
        if (str[it.index] >= 0xD800 && str[it.index] <= 0xDBFF && it.index + 1 < str.size() && str[it.index + 1] >= 0xDC00 && str[it.index + 1] <= 0xDFFF) n = 2;
        out = Value::string(str.substr(it.index, n));
        it.index += n;
        if (it.sync_wrapped) out = awaitValue(rt_, out);
        return true;
    }
    it.done = true;
    Value r = rt_.call(it.next, it.iterator, {});
    if (it.async) r = awaitValue(rt_, r);
    if (!r.isObject()) rt_.throwError("TypeError", "an iterator result must be an object");
    if (rt_.toBoolean(rt_.get(r, u"done"))) return false;
    out = rt_.get(r, u"value");
    if (it.sync_wrapped) out = awaitValue(rt_, out);
    it.done = false;
    return true;
}

// IteratorClose: return(), if it has one. `suppress` for when an error is already on its way.
void Interpreter::iterClose(IterRec& it, bool suppress) {
    if (it.done || it.array || it.string.isString()) return;
    it.done = true;
    Abrupt error;
    Value r;
    try {
        const Value ret = rt_.get(it.iterator, u"return");
        if (ret.isNullish()) return;
        r = rt_.call(ret, it.iterator, {});
        if (it.async) r = awaitValue(rt_, r);
    }
    FBX_CATCH_ABRUPT(error)
    if (suppress) return;
    if (error) error.rethrow();
    if (!r.isObject()) rt_.throwError("TypeError", "an iterator's return() must give an object");
}

template <typename F>
void Interpreter::destructureArray(Node* p, const Value& value, F&& assign) {
    IterRec it = getIterator(value, false);
    Abrupt failed;
    try {
        for (size_t i = 0; i < p->kids.size(); ++i) {
            Node* k = p->kids[i];
            if (k && k->kind == N::Rest) {
                std::vector<Value> rest;
                {
                    TempRoots roots(rt_, rest);
                    Value v;
                    while (iterStep(it, v)) rest.push_back(v);
                }
                assign(k->a, Value::object(rt_.newArray(std::move(rest))));
                break;
            }
            Value v = Value::undefined();
            Value got;
            if (iterStep(it, got)) v = got;
            if (k) assign(k, v);
        }
    }
    FBX_CATCH_ABRUPT(failed)
    if (failed) {
        iterClose(it, failed.kind == 1);
        failed.rethrow();
    }
    iterClose(it, false);
}

void Interpreter::bindPattern(Node* p, const Value& value, Env* env, bool strict, uint32_t kind) {
    switch (p->kind) {
        case N::Identifier: {
            if (kind == kVar) {
                assignName(env, p->str, value, strict, p);
            } else {
                // Where it was last time (each turn of a loop declares it again), checked.
                const size_t h = nameHash(p);
                VarMap::Entry* e = p->scope_hops == 0 ? env->vars.at(p->scope_slot, h, p->str) : nullptr;
                if (!e) {
                    e = env->vars.find(p->str, h);
                    if (!e) {
                        env->vars[p->str];
                        e = env->vars.find(p->str, h);
                    }
                    if (p->scope_hops != -2) {
                        p->scope_hops = 0;
                        p->scope_slot = VarMap::posOf(e);
                    }
                }
                Binding& b = e->second;
                b.value = value;
                b.initialized = true;
                b.is_mutable = kind != kConst;
            }
            return;
        }
        case N::AssignPattern: {
            Value v = value;
            if (v.isUndefined()) v = eval(p->b, env, strict);
            bindPattern(p->a, v, env, strict, kind);
            return;
        }
        case N::ArrayPattern:
            destructureArray(p, value, [&](Node* target, const Value& v) { bindPattern(target, v, env, strict, kind); });
            return;
        case N::ObjectPattern: {
            if (value.isNullish()) rt_.throwError("TypeError", "can't destructure " + std::string(value.isNull() ? "null" : "undefined"));
            std::vector<PropertyKey> used;
            for (Node* k : p->kids) {
                if (k->kind == N::Rest) {
                    Object* rest = rt_.newObject();
                    Object* src = rt_.toObject(value);
                    for (const PropertyKey& key : rt_.ownPropertyKeys(src)) {
                        if (std::find(used.begin(), used.end(), key) != used.end()) continue;
                        Property prop;
                        if (!rt_.getOwnProperty(src, key, prop) || !(prop.flags & kEnumerable)) continue;
                        rt_.put(rest, key, rt_.get(src, key, value), kDefaultFlags);
                    }
                    bindPattern(k->a, Value::object(rest), env, strict, kind);
                    break;
                }
                const PropertyKey key = (k->flags & kComputed) ? rt_.toPropertyKey(eval(k->a, env, strict)) : PropertyKey(k->str);
                used.push_back(key);
                bindPattern(k->b, rt_.get(value, key), env, strict, kind);
            }
            return;
        }
        default:
            // A member expression, in an assignment pattern.
            assignPattern(p, value, env, strict);
    }
}

void Interpreter::assignPattern(Node* p, const Value& value, Env* env, bool strict) {
    switch (p->kind) {
        case N::Identifier: assignName(env, p->str, value, strict, p); return;
        case N::Member: {
            const Value base = p->a->kind == N::Super ? thisValue(env) : eval(p->a, env, strict);
            const PropertyKey key = memberKey(p, env, strict);
            if (p->a->kind == N::Super) {
                rt_.set(superObject(env), key, value, base);
                return;
            }
            rt_.set(base, key, value, strict);
            return;
        }
        case N::AssignPattern: {
            Value v = value;
            if (v.isUndefined()) v = eval(p->b, env, strict);
            assignPattern(p->a, v, env, strict);
            return;
        }
        case N::ArrayPattern: {
            // As destructuring assignment orders it: a member target's reference is
            // worked out before the iterator is asked for its value.
            IterRec it = getIterator(value, false);
            Abrupt failed;
            try {
                for (Node* k : p->kids) {
                    Node* target = k;
                    Node* dflt = nullptr;
                    const bool rest = k && k->kind == N::Rest;
                    if (rest) target = k->a;
                    else if (k && k->kind == N::AssignPattern) { target = k->a; dflt = k->b; }
                    const bool member = target && target->kind == N::Member;
                    Value base;
                    PropertyKey key;
                    if (member) {
                        base = target->a->kind == N::Super ? thisValue(env) : eval(target->a, env, strict);
                        key = memberKey(target, env, strict);
                    }
                    Value v;
                    if (rest) {
                        std::vector<Value> items;
                        {
                            TempRoots roots(rt_, items);
                            Value x;
                            while (iterStep(it, x)) items.push_back(x);
                        }
                        v = Value::object(rt_.newArray(std::move(items)));
                    } else {
                        Value got;
                        if (iterStep(it, got)) v = got;
                    }
                    if (!target) continue;
                    if (dflt && v.isUndefined()) v = eval(dflt, env, strict);
                    if (member) {
                        if (target->a->kind == N::Super) rt_.set(superObject(env), key, v, base);
                        else rt_.set(base, key, v, strict);
                    } else {
                        assignPattern(target, v, env, strict);
                    }
                    if (rest) break;
                }
            }
            FBX_CATCH_ABRUPT(failed)
            if (failed) {
                iterClose(it, failed.kind == 1);
                failed.rethrow();
            }
            iterClose(it, false);
            return;
        }
        case N::ObjectPattern: {
            if (value.isNullish()) rt_.throwError("TypeError", "can't destructure " + std::string(value.isNull() ? "null" : "undefined"));
            std::vector<PropertyKey> used;
            for (Node* k : p->kids) {
                if (k->kind == N::Rest) {
                    Object* rest = rt_.newObject();
                    Object* src = rt_.toObject(value);
                    for (const PropertyKey& key : rt_.ownPropertyKeys(src)) {
                        if (std::find(used.begin(), used.end(), key) != used.end()) continue;
                        Property prop;
                        if (!rt_.getOwnProperty(src, key, prop) || !(prop.flags & kEnumerable)) continue;
                        rt_.put(rest, key, rt_.get(src, key, value), kDefaultFlags);
                    }
                    assignPattern(k->a, Value::object(rest), env, strict);
                    break;
                }
                const PropertyKey key = (k->flags & kComputed) ? rt_.toPropertyKey(eval(k->a, env, strict)) : PropertyKey(k->str);
                used.push_back(key);
                assignPattern(k->b, rt_.get(value, key), env, strict);
            }
            return;
        }
        default:
            rt_.throwError("SyntaxError", "invalid assignment target");
    }
}

// XWEB_JS_PROFILE=1: each function's own time (less what it called), the most every 5
// seconds of running, by the start of its source: for finding what a page's script spends
// its time on, where a minified script's lines say nothing.
namespace {
struct JsProfile {
    struct Fn {
        uint64_t calls = 0;
        double self_ms = 0;
    };
    std::unordered_map<const FunctionInfo*, Fn> fns;
    struct Frame {
        std::chrono::steady_clock::time_point start;
        double child_ms = 0;
    };
    std::vector<Frame> stack;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    void report() {
        std::vector<std::pair<const FunctionInfo*, Fn>> top(fns.begin(), fns.end());
        std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second.self_ms > b.second.self_ms; });
        std::fprintf(stderr, "[jsprof] ---\n");
        for (size_t i = 0; i < top.size() && i < 15; ++i) {
            std::string text = utf8(std::u16string_view(top[i].first->source).substr(0, 110));
            for (char& c : text)
                if (c == '\n') c = ' ';
            std::fprintf(stderr, "[jsprof] %7.0f ms %8llu calls  %s\n", top[i].second.self_ms, static_cast<unsigned long long>(top[i].second.calls),
                         text.c_str());
        }
        fns.clear();
    }
};
thread_local JsProfile* g_js_profile = std::getenv("XWEB_JS_PROFILE") ? new JsProfile : nullptr;

struct JsProfiled {
    const FunctionInfo* info;
    explicit JsProfiled(const FunctionInfo* i) : info(i) {
        if (g_js_profile) g_js_profile->stack.push_back({std::chrono::steady_clock::now(), 0});
    }
    ~JsProfiled() {
        JsProfile* p = g_js_profile;
        if (!p || p->stack.empty()) return;
        const auto now = std::chrono::steady_clock::now();
        const JsProfile::Frame f = p->stack.back();
        p->stack.pop_back();
        const double total = std::chrono::duration<double, std::milli>(now - f.start).count();
        JsProfile::Fn& fn = p->fns[info];
        ++fn.calls;
        fn.self_ms += total - f.child_ms;
        if (!p->stack.empty()) p->stack.back().child_ms += total;
        if (now - p->last > std::chrono::seconds(5)) {
            p->last = now;
            p->report();
        }
    }
};
}   // namespace

Value Interpreter::callScript(Object* f, const Value& this_value, std::span<const Value> args, Object* new_target) {
    FunctionInfo* info = f->code->info;
    if ((info->is_async || info->is_generator) && vmCodeFor(info))
        return startVmCoroutine(rt_, f, this_value, args);
    if (info->is_async || info->is_generator) {
        // The parameters are bound now; the body runs on a coroutine of its own. An
        // async function's failure here rejects its promise rather than throwing.
        Env* env = nullptr;
        if (info->is_async && !info->is_generator) {
            Abrupt failed;
            try {
                env = prepareCall(f, this_value, args, nullptr);
            }
            FBX_CATCH_ABRUPT(failed)
            if (failed) return rejectedPromise(rt_, failed.value);
        } else {
            env = prepareCall(f, this_value, args, nullptr);
        }
        return startCoroutineFunction(rt_, f, env);
    }
    owns_scopes_ = ownsScopes(info);
    owned_base_ = rt_.owned_stack.size();   // (its scopes there are roots while the call runs)
    // On the call stack an error's stack lists. (Put back to its depth on the way out,
    // however we leave.)
    struct Frame {
        size_t depth;
        explicit Frame(const std::u16string* name) : depth(callFrames().size()) {
            if (depth < 4096) callFrames().push_back({throwSite(), name});
        }
        ~Frame() { if (callFrames().size() > depth) callFrames().resize(depth); }
    } frame(&info->name);
    if (VmCode* code = vmCodeFor(info)) {
        rt_.safePoint();
        const JsProfiled profiled(info);
        if (light(*code, info, new_target)) return runLight(f, *code, this_value, args, new_target);
        return runVm(f, *code, this_value, args, new_target);
    }
    Env* env = prepareCall(f, this_value, args, new_target);
    EnvScope scope(rt_, env);
    // f.arguments while this call runs (see FunctionInfo::own_arguments), back after.
    struct OwnArguments {
        Object* f = nullptr;
        Value saved;
        ~OwnArguments() {
            if (f)
                if (Property* p = f->own(PropertyKey(u"arguments")); p && !(p->flags & kAccessor)) p->value = saved;
        }
    } own_arguments;
    if (info->own_arguments && !info->strict) {
        if (Property* p = f->own(PropertyKey(u"arguments")); p && !(p->flags & kAccessor))
            if (const VarMap::Entry* a = env->vars.find(u"arguments")) {
                own_arguments.f = f;
                own_arguments.saved = p->value;
                p->value = a->second.value;
            }
    }
    rt_.safePoint();
    const Value result = runBody(info, env);
    if (new_target) {
        if (result.isObject()) return result;
        if (info->derived && !result.isUndefined()) rt_.throwError("TypeError", "a derived constructor may only return an object or undefined");
        if (!env->this_initialized) rt_.throwError("ReferenceError", "a derived constructor must call super()");
        return env->this_value;
    }
    return result;
}


Value Interpreter::runBody(FunctionInfo* info, Env* env) {
    const JsProfiled profiled(info);
    if (info->expression_body) return eval(info->body, env, info->strict);
    declareLexical(env, info->body->lexical);
    Completion c = execBlock(info->body->kids, env, info->strict);
    return c.type == CT::Return ? c.value : Value::undefined();
}

Value evalCode(Runtime& rt, const std::u16string& source, Env* env, bool strict, bool direct) {
    // eval's value is its code's completion value: kept while it runs.
    struct WantValue {
        bool& flag;
        bool saved;
        ~WantValue() { flag = saved; }
    } want{rt.want_completion, rt.want_completion};
    rt.want_completion = true;
    Interpreter probe(rt, nullptr);
    EvalContext ctx;
    if (direct) ctx = probe.evalContextOf(env);
    else {
        env = rt.global_env_;
        strict = false;
    }
    // Parsed once per source (and context): eval in a loop doesn't parse again.
    std::u16string key = source;
    key += strict ? u"\x01s" : u"\x01l";
    key += ctx.new_target ? u'n' : u'-';
    key += ctx.super_property ? u'p' : u'-';
    key += ctx.super_call ? u'c' : u'-';
    for (const auto& [name, its] : ctx.privates) key += its;
    std::shared_ptr<Program> prog;
    if (const auto it = rt.eval_cache_.find(key); it != rt.eval_cache_.end()) {
        prog = it->second;
    } else {
        std::string error;
        prog.reset(parse(source, error, strict, false, &ctx).release());
        if (!prog) {
            const std::string prefix = "SyntaxError: ";
            rt.throwError("SyntaxError", error.rfind(prefix, 0) == 0 ? error.substr(prefix.size()) : error);
        }
        prog->url = "eval";
        if (rt.eval_cache_.size() > 512) rt.eval_cache_.clear();
        rt.eval_cache_[key] = prog;
    }
    const bool code_strict = strict || prog->top->strict;
    Interpreter interp(rt, prog);
    Env* lex = rt.allocate<Env>(env);
    if (code_strict) return interp.runEval(lex, lex, nullptr, true);
    Env* var_env = direct ? interp.varScopeOf(env) : rt.global_env_;
    Object* var_object = var_env && var_env->global_object ? var_env->global_object : nullptr;
    if (!var_env) {
        var_env = rt.global_env_;
        var_object = rt.global();
    }
    if (direct) {
        var_env->eval_vars = true;
        ++rt.place_gen;
        ++rt.scope_gen;
    }   // a cached place a name was found is checked past it
    return interp.runEval(lex, var_env, var_object, false);
}

Value dynamicFunction(Runtime& rt, std::span<const Value> args, const char* kind) {
    std::u16string params;
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (i) params += u",";
        params += *rt.toString(args[i]);
    }
    const std::u16string body = args.empty() ? u"" : *rt.toString(args.back());
    const std::u16string source = u"(" + std::u16string(utf16(kind)) + u" anonymous(" + params + u"\n) {\n" + body + u"\n})";
    // It must be one function and nothing else: parameters or a body that close it
    // early (`}); more code; ({`) are a syntax error, not code that runs.
    {
        std::string error;
        std::unique_ptr<Program> p = parse(source, error);
        if (!p) rt.throwError("SyntaxError", error.rfind("SyntaxError: ", 0) == 0 ? error.substr(13) : error);
        if (p->root->kids.size() != 1 || p->root->kids[0]->kind != N::ExprStmt || p->root->kids[0]->a->kind != N::FunctionExpr)
            rt.throwError("SyntaxError", "the parameters or body of a function made from source close it early");
    }
    return evalCode(rt, source, nullptr, false, false);
}

void instantiateModuleScope(Runtime& rt, const std::shared_ptr<Program>& prog, Env* env) {
    Interpreter interp(rt, prog);
    interp.instantiateModule(env);
}

void runModuleStatements(Runtime& rt, const std::shared_ptr<Program>& prog, Env* env) {
    Interpreter interp(rt, prog);
    interp.runModule(env);
}

Value runFunctionBody(Runtime& rt, Object* f, Env* env) {
    Interpreter interp(rt, f->code->program);
    return interp.runInEnv(f->code->info, env);
}

// A coroutine's body the VM runs: its parameters bound from the call's arguments, kept.
Value runVmCoroutineBody(Runtime& rt, Coroutine& co) {
    Object* f = co.function;
    VmCode* code = vmCodeFor(f->code->info);
    Interpreter interp(rt, f->code->program);
    return interp.runVm(f, *code, co.vm_this, co.vm_args, nullptr);
}

// Where a class's instance field initializer runs: the class's scope, not its
// constructor's (whose parameters it mustn't see: Lenis's `animate = new n` with a
// parameter `n`), with `this` the new object and `super` the prototype's.
Env* Interpreter::fieldEnv(Object* ctor, const Value& this_value) {
    Env* e = newEnv(ctor->code->closure);
    e->is_function = true;
    e->this_value = this_value;
    e->home = ctor->code->home;
    e->field_init = true;
    return e;
}

Env* Interpreter::prepareCall(Object* f, const Value& this_value, std::span<const Value> args, Object* new_target) {
    FunctionData& code = *f->code;
    FunctionInfo* info = code.info;
    const bool strict = info->strict;
    Env* env = newEnv(code.closure);
    if (!info->arrow) {
        env->is_function = true;
        env->function = f;
        env->home = code.home;
        env->new_target = new_target;
        if (new_target) {
            if (info->derived) {
                env->this_initialized = false;
            } else {
                // The new object, from new.target's prototype.
                const Value proto = rt_.get(Value::object(new_target), u"prototype");
                Object* obj = rt_.newObject(proto.isObject() ? proto.asObject() : rt_.object_prototype);
                env->this_value = Value::object(obj);
            }
        } else if (strict) {
            env->this_value = this_value;
        } else if (this_value.isNullish() || this_value.isEmpty()) {
            env->this_value = Value::object(rt_.global());
        } else {
            env->this_value = Value::object(rt_.toObject(this_value));
        }
    }
    env->vars.reserve(info->params.size() + info->var_names.size() + info->function_decls.size() + (info->uses_arguments ? 1 : 0));
    EnvScope scope(rt_, env);   // while the parameters' defaults run
    // Parameters.
    if (info->simple_params) {
        for (size_t i = 0; i < info->params.size(); ++i) {
            Node* p = info->params[i];
            env->vars.bind(p->str, nameHash(p)) = Binding{i < args.size() ? args[i] : Value::undefined()};
        }
    }
    if (info->uses_arguments && !info->arrow) {
        Object* a = rt_.allocate<Object>(rt_.object_prototype, ObjectClass::Arguments);
        for (size_t i = 0; i < args.size(); ++i) a->define(PropertyKey(utf16(std::to_string(i))), {args[i]});
        a->define(u"length", {Value::number(static_cast<double>(args.size())), nullptr, nullptr, kWritable | kConfigurable});
        a->define(PropertyKey(rt_.sym_iterator), {rt_.get(Value::object(rt_.array_prototype), u"values"), nullptr, nullptr, kWritable | kConfigurable});
        // callee: the function itself, in sloppy code with plain parameters (frameworks'
        // `o.extend = arguments.callee`); in strict code, %ThrowTypeError% both ways.
        if (!info->strict && info->simple_params) {
            a->define(u"callee", {Value::object(f), nullptr, nullptr, kWritable | kConfigurable});
        } else if (const Property* caller = rt_.function_prototype->own(PropertyKey(u"caller")); caller && caller->getter) {
            a->define(u"callee", {Value::undefined(), caller->getter, caller->getter, kAccessor});
        }
        if (!env->vars.count(u"arguments")) env->vars[u"arguments"] = Binding{Value::object(a)};
    }
    if (!info->simple_params) {
        // Every parameter is in its dead zone until its turn: `(a = b, b) => …` throws.
        std::vector<Node*> todo(info->params.begin(), info->params.end());
        while (!todo.empty()) {
            Node* p = todo.back();
            todo.pop_back();
            if (!p) continue;
            switch (p->kind) {
                case N::Identifier: env->vars[p->str] = Binding{Value::undefined(), true, false}; break;
                case N::AssignPattern: case N::Rest: todo.push_back(p->a); break;
                case N::ArrayPattern: todo.insert(todo.end(), p->kids.begin(), p->kids.end()); break;
                case N::ObjectPattern: for (Node* k : p->kids) todo.push_back(k->kind == N::PatternProperty ? k->b : k->a); break;
                default: break;
            }
        }
        for (size_t i = 0; i < info->params.size(); ++i) {
            Node* p = info->params[i];
            if (p->kind == N::Rest) {
                std::vector<Value> rest;
                for (size_t j = i; j < args.size(); ++j) rest.push_back(args[j]);
                bindPattern(p->a, Value::object(rt_.newArray(std::move(rest))), env, strict, kLet);
                break;
            }
            bindPattern(p, i < args.size() ? args[i] : Value::undefined(), env, strict, kLet);
        }
    }
    // Hoisting: var names (not over parameters), then function declarations.
    if (info->var_hashes.size() != info->var_names.size()) {
        info->var_hashes.clear();
        for (const auto& name : info->var_names) info->var_hashes.push_back(VarMap::hashOf(name));
    }
    for (size_t i = 0; i < info->var_names.size(); ++i) {
        const std::u16string& name = info->var_names[i];
        if (!env->vars.find(name, info->var_hashes[i])) env->vars.bind(name, info->var_hashes[i]) = Binding{};
    }
    for (Node* d : info->function_decls) env->vars[d->str] = Binding{Value::object(makeFunction(d->fn, env, nullptr))};
    if (new_target && info->is_class_constructor && !info->derived) {
        Object* obj = env->this_value.asObject();
        for (Node* field : info->fields) {
            Env* fenv = fieldEnv(env->function, env->this_value);
            const PropertyKey key = (field->flags & kComputed) ? rt_.toPropertyKey(eval(field->a, fenv, true)) : PropertyKey(field->str);
            const Value v = field->b ? eval(field->b, fenv, true) : Value::undefined();
            defineField(obj, key, v);
        }
    }
    return env;
}

// ── Statements ──

// How deep evaluation may nest in C++ before it's an error rather than a crash.
constexpr size_t kMaxEvalDepth = 1'000'000;   // the stack's own limit is what usually stops it

struct EvalDepth {
    Runtime& rt;
    explicit EvalDepth(Runtime& r) : rt(r) {
        const char* sp = static_cast<char*>(__builtin_frame_address(0));
        if (++rt.eval_depth > kMaxEvalDepth || stackTooDeep(rt, sp)) {
            --rt.eval_depth;
            rt.throwError("RangeError", "too much recursion");
        }
    }
    ~EvalDepth() { --rt.eval_depth; }
};

void Interpreter::hoistBlockFunctions(const std::vector<Node*>& stmts, Env* env) {
    for (Node* s : stmts) {
        if (s->kind != N::FunctionDecl) continue;
        Object* fn = makeFunction(s->fn, env, nullptr);
        env->vars[s->str] = Binding{Value::object(fn)};
    }
}

Completion Interpreter::execBlock(const std::vector<Node*>& stmts, Env* env, bool strict) {
    Completion last;
    last.value = Value::empty();
    for (Node* s : stmts) {
        Completion c = exec(s, env, strict);
        if (c.type != CT::Normal) {
            if (c.value.isEmpty()) c.value = last.value;
            return c;
        }
        if (!c.value.isEmpty()) last.value = c.value;
    }
    return last;
}

void Interpreter::declare(Node* decl, Env* env, bool strict) {
    const uint32_t kind = decl->flags & (kVar | kLet | kConst);
    for (Node* d : decl->kids) {
        if (kind == kVar) {
            if (!d->b) continue;
            const Value v = eval(d->b, env, strict);
            bindPattern(d->a, v, env, strict, kVar);
        } else {
            const Value v = d->b ? eval(d->b, env, strict) : Value::undefined();
            bindPattern(d->a, v, env, strict, kind);
        }
    }
}

// The site errors are reported at: this node, in this interpreter's program.
void Interpreter::here(const Name* n) {
    ThrowSite& site = throwSite();
    site.url = &prog_->url;
    site.line_starts = &prog_->line_starts;
    site.line = n->line;
    site.offset = n->offset;
}

Completion Interpreter::exec(Node* n, Env* env, bool strict) {
    rt_.step();
    ThrowSite& site = throwSite();
    site.url = &prog_->url;
    site.line_starts = &prog_->line_starts;
    site.line = n->line;
    site.offset = n->offset;
    EvalDepth depth(rt_);
    switch (n->kind) {
        case N::ExprStmt:
            if (!rt_.want_completion) {
                (void)eval(n->a, env, strict);
                return {CT::Normal, Value::empty()};
            }
            return {CT::Normal, eval(n->a, env, strict)};
        case N::VarDecl: declare(n, env, strict); return {CT::Normal, Value::empty()};
        case N::FunctionDecl: {
            // Hoisted already at its function's start; a block's at the block's start.
            // Annex B: the name is also the enclosing function's var.
            Env* where = nullptr;
            if (strict) return {CT::Normal, Value::empty()};
            if (Binding* b = findBinding(env, n->str, &where)) {
                Env* fenv = functionEnv(env);
                if (fenv && fenv != where && fenv->vars.count(n->str)) fenv->vars[n->str].value = b->value;
                else if (fenv && fenv->global_object && fenv != where) rt_.set(fenv->global_object, n->str, b->value, Value::object(fenv->global_object));
            }
            return {CT::Normal, Value::empty()};
        }
        case N::ClassDecl: {
            Object* c = classDefinition(n, env);
            Binding& b = env->vars[n->str];
            b.value = Value::object(c);
            b.initialized = true;
            return {CT::Normal, Value::empty()};
        }
        case N::Return: return {CT::Return, n->a ? eval(n->a, env, strict) : Value::undefined()};
        case N::If: {
            if (rt_.toBoolean(eval(n->a, env, strict))) return exec(n->b, env, strict);
            if (n->c) return exec(n->c, env, strict);
            return {CT::Normal, Value::undefined()};
        }
        case N::Block: {
            if (!n->lexical && std::none_of(n->kids.begin(), n->kids.end(), [](Node* k) { return k->kind == N::FunctionDecl; }))
                return execBlock(n->kids, env, strict);
            // A call whose scopes can't be kept (ownsScopes) has no use for a block's once
            // it's done: the same one again, as for each turn of a loop (a hash's 64 rounds,
            // each a new scope, were a tenth of their time in allocating them).
            if (owns_scopes_) {
                ReusedScope& r = block_scopes_[n];
                if (!r.busy) {
                    if (r.env) r.env->outer = env;
                    else r.env = newEnv(env);
                    struct Busy {
                        bool& b;
                        ~Busy() { b = false; }
                    } busy{r.busy};
                    r.busy = true;
                    Env* block = r.env;
                    declareLexical(block, n->lexical);
                    hoistBlockFunctions(n->kids, block);
                    EnvScope scope(rt_, block);
                    return execBlock(n->kids, block, strict);
                }
            }
            Env* block = newEnv(env);
            declareLexical(block, n->lexical);
            hoistBlockFunctions(n->kids, block);
            EnvScope scope(rt_, block);
            return execBlock(n->kids, block, strict);
        }
        case N::Empty: case N::Debugger: return {CT::Normal, Value::empty()};
        case N::With: {
            const Value o = eval(n->a, env, strict);
            if (o.isNullish()) rt_.throwError("TypeError", "with needs an object");
            Env* scope = newEnv(env);
            scope->with_object = rt_.toObject(o);
            EnvScope in(rt_, scope);
            Completion c = exec(n->b, scope, strict);
            if (c.value.isEmpty()) c.value = Value::undefined();
            return c;
        }
        case N::Throw: throw Thrown{eval(n->a, env, strict)};
        case N::Try: return tryStatement(n, env, strict);
        case N::Break: return {CT::Break, Value::empty(), n->str.empty() ? nullptr : &n->str};
        case N::Continue: return {CT::Continue, Value::empty(), n->str.empty() ? nullptr : &n->str};
        case N::Labeled: {
            Node* body = n->a;
            Completion c;
            if (body->kind == N::For) c = forStatement(body, env, strict, &n->str);
            else if (body->kind == N::ForIn || body->kind == N::ForOf) c = forInOf(body, env, strict, &n->str);
            else if (body->kind == N::Switch) c = switchStatement(body, env, strict, &n->str);
            else if (body->kind == N::While || body->kind == N::DoWhile) {
                // Labeled while loops go through the general path with the label.
                bool stop = false;
                Value last;
                if (body->kind == N::DoWhile) {
                    do {
                        Completion bc = execLoopBody(body->a, env, strict, &n->str, stop, last);
                        if (stop) return bc;
                    } while (rt_.toBoolean(eval(body->b, env, strict)));
                } else {
                    while (rt_.toBoolean(eval(body->a, env, strict))) {
                        Completion bc = execLoopBody(body->b, env, strict, &n->str, stop, last);
                        if (stop) return bc;
                    }
                }
                return {CT::Normal, last};
            } else c = exec(body, env, strict);
            if (c.type == CT::Break && c.label && *c.label == n->str) return {CT::Normal, c.value};
            return c;
        }
        case N::While: {
            bool stop = false;
            Value last;
            while (rt_.toBoolean(eval(n->a, env, strict))) {
                Completion c = execLoopBody(n->b, env, strict, nullptr, stop, last);
                if (stop) return c;
            }
            return {CT::Normal, last};
        }
        case N::DoWhile: {
            bool stop = false;
            Value last;
            do {
                Completion c = execLoopBody(n->a, env, strict, nullptr, stop, last);
                if (stop) return c;
            } while (rt_.toBoolean(eval(n->b, env, strict)));
            return {CT::Normal, last};
        }
        case N::For: return forStatement(n, env, strict, nullptr);
        case N::ForIn: case N::ForOf: return forInOf(n, env, strict, nullptr);
        case N::Switch: return switchStatement(n, env, strict, nullptr);
        case N::ImportDecl: return {CT::Normal, Value::empty()};   // bound when the module was linked
        case N::ExportDecl: {
            if (!n->a) return {CT::Normal, Value::empty()};
            if (n->a->kind == N::VarDecl || n->a->kind == N::FunctionDecl || n->a->kind == N::ClassDecl) return exec(n->a, env, strict);
            if (n->flags & kHoisted) return {CT::Normal, Value::empty()};   // made when the module was linked
            // export default <expression>
            const Value v = eval(n->a, env, strict);
            Binding& b = env->vars[u"*default*"];
            b.value = v;
            b.initialized = true;
            return {CT::Normal, Value::empty()};
        }
        default: rt_.throwError("SyntaxError", "unexpected statement");
    }
}

// A loop body's completion: `stop` when the loop should end (with that completion).
Completion Interpreter::execLoopBody(Node* body, Env* env, bool strict, const std::u16string* label, bool& stop, Value& last) {
    rt_.safePoint();   // each round of a loop: where a long script makes its garbage
    Completion c = exec(body, env, strict);
    if (!c.value.isEmpty()) last = c.value;
    stop = false;
    if (c.type == CT::Break) {
        stop = true;
        if (!c.label || (label && *c.label == *label)) return {CT::Normal, last};
        return c;
    }
    if (c.type == CT::Continue) {
        if (!c.label || (label && *c.label == *label)) return {CT::Normal, last};
        stop = true;
        return c;
    }
    if (c.type == CT::Return) {
        stop = true;
        return c;
    }
    return c;
}

Completion Interpreter::forStatement(Node* n, Env* env, bool strict, const std::u16string* label) {
    Env* loop = env;
    // Only something that keeps a scope (a function made in the loop, or a direct eval)
    // can tell each iteration's copy from one shared binding: without one, no copies.
    if (!(n->flags & kCaptureKnown)) {
        bool captures = false;
        std::vector<Node*> todo{n->a, n->b, n->c, n->d};
        while (!todo.empty() && !captures) {
            Node* k = todo.back();
            todo.pop_back();
            if (!k) continue;
            if (k->fn || k->kind == N::FunctionExpr || k->kind == N::Arrow || k->kind == N::FunctionDecl || k->kind == N::ClassExpr ||
                k->kind == N::ClassDecl || k->kind == N::Method || (k->kind == N::Identifier && k->str == u"eval")) {
                captures = true;
                break;
            }
            todo.insert(todo.end(), {k->a, k->b, k->c, k->d});
            todo.insert(todo.end(), k->kids.begin(), k->kids.end());
        }
        n->flags |= kCaptureKnown | (captures ? kCaptures : 0u);
    }
    const bool per_iteration = n->a && n->a->kind == N::VarDecl && (n->a->flags & (kLet | kConst)) && (n->flags & kCaptures);
    if (n->lexical) {
        loop = newEnv(env);
        declareLexical(loop, n->lexical);
    }
    EnvScope scope(rt_, loop);
    if (n->a) {
        if (n->a->kind == N::VarDecl) declare(n->a, loop, strict);
        else eval(n->a, loop, strict);
    }
    Value last;
    bool stop = false;
    while (true) {
        // let: each iteration its own copy, so closures see that iteration's value.
        Env* iter = loop;
        if (per_iteration) {
            iter = newEnv(env);
            iter->vars = loop->vars;
        }
        if (n->b && !rt_.toBoolean(eval(n->b, iter, strict))) break;
        Completion c = execLoopBody(n->d, iter, strict, label, stop, last);
        if (stop) return c;
        if (per_iteration) {
            Env* next = newEnv(env);
            next->vars = iter->vars;
            loop = next;
        }
        if (n->c) eval(n->c, loop, strict);
    }
    return {CT::Normal, last};
}

Completion Interpreter::forInOf(Node* n, Env* env, bool strict, const std::u16string* label) {
    const uint32_t decl = n->flags & (kVar | kLet | kConst);
    // The right side sees the loop's names in their dead zone.
    Env* tdz = env;
    if (decl & (kLet | kConst)) {
        tdz = newEnv(env);
        std::vector<std::u16string> names;
        std::vector<Node*> todo{n->a};
        while (!todo.empty()) {
            Node* p = todo.back();
            todo.pop_back();
            if (!p) continue;
            if (p->kind == N::Identifier) tdz->vars[p->str] = Binding{Value::undefined(), true, false};
            else if (p->kind == N::AssignPattern || p->kind == N::Rest) todo.push_back(p->a);
            else if (p->kind == N::ArrayPattern) todo.insert(todo.end(), p->kids.begin(), p->kids.end());
            else if (p->kind == N::ObjectPattern) for (Node* k : p->kids) todo.push_back(k->kind == N::PatternProperty ? k->b : k->a);
        }
    }
    const Value subject = eval(n->b, tdz, strict);
    if (n->kind == N::ForOf) return forOf(n, env, strict, label, subject, decl);
    std::vector<Value> items;
    if (n->kind == N::ForIn) {
        if (subject.isNullish()) return {CT::Normal, Value::undefined()};
        // Enumerable string keys, own then inherited, each name once.
        Object* o = rt_.toObject(subject);
        std::unordered_set<std::u16string> seen;
        WayUp up{rt_};
        for (Object* cur = o; cur; cur = rt_.getPrototypeOf(up.from(cur))) {
            for (const PropertyKey& k : rt_.ownPropertyKeys(cur)) {
                if (k.isSymbol() || !seen.insert(k.name).second) continue;
                Property p;
                if (!rt_.getOwnProperty(cur, k, p) || !(p.flags & kEnumerable)) continue;
                items.push_back(Value::string(k.name.str()));
            }
        }
    }
    Value last;
    bool stop = false;
    for (const Value& item : items) {
        Env* iter = env;
        if (decl & (kLet | kConst)) {
            iter = newEnv(env);
            bindPattern(n->a, item, iter, strict, decl);
        } else if (decl == kVar) {
            bindPattern(n->a, item, env, strict, kVar);
        } else {
            assignPattern(n->a, item, env, strict);
        }
        EnvScope scope(rt_, iter);
        Completion c = execLoopBody(n->c, iter, strict, label, stop, last);
        if (stop) return c;
    }
    return {CT::Normal, last};
}

// for (… of …) and for await (… of …): one value at a time, and the iterator closed
// when the loop is left early.
Completion Interpreter::forOf(Node* n, Env* env, bool strict, const std::u16string* label, const Value& subject, uint32_t decl) {
    IterRec it = getIterator(subject, (n->flags & kAwait) != 0);
    Value last;
    bool stop = false;
    while (true) {
        Value item;
        if (!iterStep(it, item)) break;
        Completion c;
        Abrupt abrupt;
        try {
            Env* iter = env;
            if (decl & (kLet | kConst)) {
                iter = newEnv(env);
                bindPattern(n->a, item, iter, strict, decl);
            } else if (decl == kVar) {
                bindPattern(n->a, item, env, strict, kVar);
            } else {
                assignPattern(n->a, item, env, strict);
            }
            EnvScope scope(rt_, iter);
            c = execLoopBody(n->c, iter, strict, label, stop, last);
        }
        FBX_CATCH_ABRUPT(abrupt)
        if (abrupt) {
            iterClose(it, abrupt.kind == 1);
            abrupt.rethrow();
        }
        if (stop) {
            iterClose(it, false);
            return c;
        }
    }
    return {CT::Normal, last};
}

Completion Interpreter::tryStatement(Node* n, Env* env, bool strict) {
    // The catch and finally blocks run after the C++ handler has finished: a yield or
    // await in them suspends the coroutine, which mustn't happen mid-handler.
    Completion result;
    Abrupt abrupt;
    try {
        result = exec(n->a, env, strict);
    }
    FBX_CATCH_ABRUPT(abrupt)
    if (abrupt.kind == 1 && n->c) {
        const Value thrown = abrupt.value;
        abrupt = Abrupt{};
        try {
            Env* catch_env = newEnv(env);
            EnvScope scope(rt_, catch_env);
            if (n->b) bindPattern(n->b, thrown, catch_env, strict, kLet);
            result = exec(n->c, catch_env, strict);
        }
        FBX_CATCH_ABRUPT(abrupt)
    }
    if (n->d) {
        Completion f = exec(n->d, env, strict);
        if (f.type != CT::Normal) return f;   // finally's own break, continue or return wins
    }
    if (abrupt) abrupt.rethrow();
    return result;
}

Completion Interpreter::switchStatement(Node* n, Env* env, bool strict, const std::u16string* label) {
    const Value d = eval(n->a, env, strict);
    Env* block = newEnv(env);
    declareLexical(block, n->lexical);
    for (Node* c : n->kids) hoistBlockFunctions(c->kids, block);
    EnvScope scope(rt_, block);
    size_t start = n->kids.size();
    for (size_t i = 0; i < n->kids.size() && start == n->kids.size(); ++i)
        if (n->kids[i]->a && Runtime::strictEquals(d, eval(n->kids[i]->a, block, strict))) start = i;
    if (start == n->kids.size())
        for (size_t i = 0; i < n->kids.size(); ++i)
            if (!n->kids[i]->a) start = i;
    Value last;
    for (size_t i = start; i < n->kids.size(); ++i) {
        Completion c = execBlock(n->kids[i]->kids, block, strict);
        if (!c.value.isEmpty()) last = c.value;
        if (c.type == CT::Break && (!c.label || (label && *c.label == *label))) return {CT::Normal, last};
        if (c.type != CT::Normal) return c;
    }
    return {CT::Normal, last};
}

Object* Interpreter::classDefinition(Node* n, Env* env) {
    Env* class_env = newEnv(env);
    const std::u16string& name = n->str.empty() ? n->fn->name : n->str;
    if (!n->str.empty()) class_env->vars[n->str] = Binding{Value::undefined(), false, false};
    for (const auto& [own, key] : n->fn->eval_privates) class_env->vars[own] = Binding{Value::string(key), false, true};
    Object* parent_proto = rt_.object_prototype;
    Object* parent_ctor = rt_.function_prototype;
    if (n->a) {
        const Value super_class = eval(n->a, class_env, true);
        if (super_class.isNull()) {
            parent_proto = nullptr;
        } else {
            if (!rt_.isConstructor(super_class)) rt_.throwError("TypeError", "a class can only extend a constructor or null");
            parent_ctor = super_class.asObject();
            const Value pp = rt_.get(super_class, u"prototype");
            if (!pp.isObject() && !pp.isNull()) rt_.throwError("TypeError", "the superclass's prototype must be an object or null");
            parent_proto = pp.isObject() ? pp.asObject() : nullptr;
        }
    }
    Object* proto = rt_.allocate<Object>(parent_proto);
    Object* ctor = makeFunction(n->fn, class_env, proto);
    ctor->prototype = parent_ctor;
    ctor->class_constructor = true;
    ctor->constructor = true;
    ctor->derived = n->a != nullptr;
    ctor->define(u"prototype", {Value::object(proto), nullptr, nullptr, 0});
    ctor->define(u"name", {Value::string(name), nullptr, nullptr, kConfigurable});
    proto->define(u"constructor", {Value::object(ctor), nullptr, nullptr, kWritable | kConfigurable});
    // Static fields and blocks run after the methods are made and the class's name is
    // bound, in order: `static x = Foo.make()` and static { ... } see all of it.
    std::vector<std::pair<Node*, PropertyKey>> statics;
    for (Node* m : n->kids) {
        Object* target = (m->flags & kStatic) ? ctor : proto;
        if (m->flags & kStaticBlock) {
            statics.emplace_back(m, PropertyKey(std::u16string()));
            continue;
        }
        const PropertyKey key = (m->flags & kComputed) ? rt_.toPropertyKey(eval(m->a, class_env, true)) : PropertyKey(m->str);
        if (m->flags & kField) {
            if (m->flags & kStatic) statics.emplace_back(m, key);
            continue;
        }
        Object* fn = makeFunction(m->fn, class_env, target);
        if (m->flags & (kGetter | kSetter)) {
            Property* existing = target->own(key);
            Property p = existing && (existing->flags & kAccessor) ? *existing : Property{Value::undefined(), nullptr, nullptr, kConfigurable | kAccessor};
            if (m->flags & kGetter) p.getter = fn;
            else p.setter = fn;
            target->define(key, p);
        } else {
            // (A private method can't be assigned to.)
            target->define(key, {Value::object(fn), nullptr, nullptr, static_cast<uint8_t>(isPrivateKey(key) ? kConfigurable : kWritable | kConfigurable)});
        }
    }
    if (!n->str.empty()) {
        class_env->vars[n->str].value = Value::object(ctor);
        class_env->vars[n->str].initialized = true;
    }
    std::vector<Value> held{Value::object(ctor), Value::object(proto)};
    TempRoots keep(rt_, held);
    for (const auto& [m, key] : statics) {
        if (m->flags & kStaticBlock) {
            Object* block = makeFunction(m->fn, class_env, ctor);
            (void)rt_.call(Value::object(block), Value::object(ctor), {});
            continue;
        }
        Env* fenv = newEnv(class_env);
        fenv->is_function = true;
        fenv->this_value = Value::object(ctor);
        fenv->home = ctor;
        fenv->field_init = true;
        const Value v = m->b ? eval(m->b, fenv, true) : Value::undefined();
        defineField(ctor, key, v);
    }
    return ctor;
}

// ── Expressions ──

const PropertyKey& Interpreter::memberKey(Node* m, Env* env, bool strict, PropertyKey&& scratch) {
    if (m->flags & kComputed) {
        scratch = rt_.toPropertyKey(eval(m->b, env, strict));
        return scratch;
    }
    if (!m->key) m->key = std::make_unique<PropertyKey>(m->str);
    return *m->key;
}

Value Interpreter::superBase(Env* env) {
    Env* f = functionEnv(env);
    // Arrows look through to their enclosing method.
    while (f && !f->home && f->outer) f = functionEnv(f->outer);
    if (!f || !f->home) rt_.throwError("SyntaxError", "super isn't allowed here");
    return Value::object(f->home->prototype);
}

std::vector<Value> Interpreter::evalArgs(const std::vector<Node*>& args, Env* env, bool strict) {
    std::vector<Value> out;
    out.reserve(args.size());
    TempRoots roots(rt_, out);
    for (Node* a : args) {
        if (a->kind == N::Spread) {
            const std::vector<Value> items = rt_.iterateToList(eval(a->a, env, strict));
            out.insert(out.end(), items.begin(), items.end());
        } else {
            out.push_back(eval(a, env, strict));
        }
    }
    return out;
}

Value Interpreter::evalNode(Node* n, Env* env, bool strict) {
    // Leaves first: nothing in them recurses but through a call, which checks its own depth.
    switch (n->kind) {
        case N::String:
            if (!n->literal) n->literal = std::make_unique<JSString>(JSString::make(n->str));
            return Value::string(*n->literal);
        default: break;
    }
    EvalDepth depth(rt_);
    switch (n->kind) {
        case N::Number: return Value::number(n->number);
        case N::BigInt: {
            const auto b = bigint::parseLiteral(n->str);
            if (!b) rt_.throwError("SyntaxError", "invalid BigInt literal");
            return Value::bigint(JSString::make(bigint::encode(*b)));
        }
        case N::String: return Value::string(n->str);
        case N::Boolean: return Value::boolean((n->flags & 1) != 0);   // other bits: parenthesized
        case N::Null: return Value::null();
        case N::Identifier: return lookup(env, n->str, nameHash(n), &nameKey(n));
        case N::This: return thisValue(env);
        case N::Template: return evalTemplate(n, env, strict);
        case N::TaggedTemplate: return evalTagged(n, env, strict);
        case N::Regex: return Value::object(rt_.newRegExp(n->str, n->str2));
        case N::Array: return evalArray(n, env, strict);
        case N::Object: return evalObject(n, env, strict);
        case N::FunctionExpr: {
            if (n->str.empty()) return Value::object(makeFunction(n->fn, env, nullptr));
            // A named function expression sees its own name.
            Env* named = newEnv(env);
            Object* f = makeFunction(n->fn, named, nullptr);
            Binding self{Value::object(f), false, true};
            self.function_name = true;
            named->vars[n->str] = self;
            return Value::object(f);
        }
        case N::Arrow: return Value::object(makeFunction(n->fn, env, nullptr));
        case N::ClassExpr: return Value::object(classDefinition(n, env));
        case N::Unary: return evalUnary(n, env, strict);
        case N::Update: return evalUpdate(n, env, strict);
        case N::Assign: return evalAssign(n, env, strict);
        case N::Conditional: return rt_.toBoolean(eval(n->a, env, strict)) ? eval(n->b, env, strict) : eval(n->c, env, strict);
        case N::Sequence: {
            Value v;
            for (Node* k : n->kids) v = eval(k, env, strict);
            return v;
        }
        case N::Logical: {
            const Value l = eval(n->a, env, strict);
            if (n->op == Op::And) return rt_.toBoolean(l) ? eval(n->b, env, strict) : l;
            if (n->op == Op::Or) return rt_.toBoolean(l) ? l : eval(n->b, env, strict);
            return l.isNullish() ? eval(n->b, env, strict) : l;
        }
        case N::Binary: {
            // The usual case, a single operator: no list to build.
            if (n->a->kind != N::Binary) {
                const Value l = eval(n->a, env, strict);
                const Value r = eval(n->b, env, strict);
                return binaryOp(n->op, l, r);
            }
            // A long left-leaning chain (a + b + c + ...) in a loop, not by recursion. (A
            // short one's list on the stack: a hash's `x ^ y ^ z` allocated one each time.)
            Node* small[32];
            size_t count = 0;
            std::vector<Node*> spine;
            Node* left = n;
            while (left->kind == N::Binary && count < 1'000'000) {
                if (count < std::size(small)) small[count] = left;
                else {
                    if (spine.empty()) spine.assign(small, small + count);
                    spine.push_back(left);
                }
                ++count;
                left = left->a;
            }
            Node* const* chain = spine.empty() ? small : spine.data();
            Value acc = eval(left, env, strict);
            for (size_t i = count; i-- > 0;) {
                const Value r = eval(chain[i]->b, env, strict);
                acc = binaryOp(chain[i]->op, acc, r);
            }
            return acc;
        }
        case N::Member: {
            if (n->a->kind == N::Super) {
                here(n);
                return rt_.get(superObject(env), memberKey(n, env, strict), thisValue(env));
            }
            const Value base = eval(n->a, env, strict);
            if (cut_) return Value::undefined();
            // Reading from it is what may fail here; its program too, as evaluating the
            // base may have run another's (a getter, a proxy's trap).
            here(n);
            if ((n->flags & kOptional) && base.isNullish()) return cutShort();
            // An array's element by a number: not by the number's text, made and read back.
            if ((n->flags & kComputed) && base.isObject() && base.asObject()->cls == ObjectClass::Array) {
                const Value k = eval(n->b, env, strict);
                if (k.isNumber()) {
                    const Object* o = base.asObject();
                    const double d = k.asNumber();
                    if (d >= 0 && d < static_cast<double>(o->elements.size())) {
                        const auto i = static_cast<size_t>(d);
                        if (static_cast<double>(i) == d && !o->elements[i].isEmpty()) return o->elements[i];
                    }
                }
                return rt_.get(base, rt_.toPropertyKey(k));
            }
            return rt_.get(base, memberKey(n, env, strict));
        }
        case N::OptionalChain: {
            Value v = eval(n->a, env, strict);
            cut_ = false;   // (as far as it goes: v is undefined then)
            return v;
        }
        case N::Call:
            here(n);
            return evalCall(n, env, strict);
        case N::New:
            here(n);
            throwSite().line = n->line;
            throwSite().offset = n->offset;
            return evalNew(n, env, strict);
        case N::NewTarget: {
            Env* f = functionEnv(env);
            return f && f->new_target ? Value::object(f->new_target) : Value::undefined();
        }
        case N::Yield: {
            const Value v = n->a ? eval(n->a, env, strict) : Value::undefined();
            if (n->flags & kSpreadProp) return generatorDelegate(rt_, v);
            return generatorYield(rt_, v);
        }
        case N::Await: return awaitValue(rt_, eval(n->a, env, strict));
        case N::ImportCall: {
            const Value spec = eval(n->a, env, strict);
            return dynamicImport(rt_, spec, prog_->url);
        }
        case N::ImportMeta: return Value::object(importMeta(rt_, prog_->url));
        case N::Spread: rt_.throwError("SyntaxError", "unexpected ...");
        default: rt_.throwError("SyntaxError", "unexpected expression");
    }
}

namespace {

// Abstract relational comparison: true, false, or undefined (NaN) as -1.
int lessThan(Runtime& rt, const Value& a, const Value& b, bool left_first) {
    Value pa, pb;
    if (left_first) {
        pa = rt.toPrimitive(a, "number");
        pb = rt.toPrimitive(b, "number");
    } else {
        pb = rt.toPrimitive(b, "number");
        pa = rt.toPrimitive(a, "number");
    }
    if (pa.isString() && pb.isString()) return pa.asString() < pb.asString() ? 1 : 0;
    if (pa.isBigInt() || pb.isBigInt()) {
        // A BigInt against a string (parsed), a number, or another BigInt.
        if (pa.isBigInt() && pb.isString()) {
            const auto y = bigint::parse(pb.asString());
            if (!y) return -1;
            return bigint::compare(bigint::decode(pa.bigintDigits()), *y) < 0 ? 1 : 0;
        }
        if (pa.isString() && pb.isBigInt()) {
            const auto x = bigint::parse(pa.asString());
            if (!x) return -1;
            return bigint::compare(*x, bigint::decode(pb.bigintDigits())) < 0 ? 1 : 0;
        }
        if (pa.isBigInt() && pb.isBigInt()) return bigint::compare(bigint::decode(pa.bigintDigits()), bigint::decode(pb.bigintDigits())) < 0 ? 1 : 0;
        if (pa.isBigInt()) {
            const double y = rt.toNumber(pb);
            const int c = bigint::compareWithDouble(bigint::decode(pa.bigintDigits()), y);
            return c == 2 ? -1 : c < 0 ? 1 : 0;
        }
        const double x = rt.toNumber(pa);
        const int c = bigint::compareWithDouble(bigint::decode(pb.bigintDigits()), x);
        return c == 2 ? -1 : c > 0 ? 1 : 0;
    }
    const double x = rt.toNumber(pa), y = rt.toNumber(pb);
    if (std::isnan(x) || std::isnan(y)) return -1;
    return x < y ? 1 : 0;
}

// A binary operator on BigInts; a TypeError when the other side isn't one.
Value bigintOp(Runtime& rt, Op op, const Value& a, const Value& b) {
    if (!a.isBigInt() || !b.isBigInt()) rt.throwError("TypeError", "can't mix BigInt and other types: use explicit conversions");
    using namespace bigint;
    const Big x = decode(a.bigintDigits()), y = decode(b.bigintDigits());
    Big out;
    switch (op) {
        case Op::Add: out = add(x, y); break;
        case Op::Sub: out = sub(x, y); break;
        case Op::Mul:
            if (bitLength(x) + bitLength(y) > kMaxBits) rt.throwError("RangeError", "Maximum BigInt size exceeded");
            out = mul(x, y);
            break;
        case Op::Div: case Op::Mod: {
            Big q, r;
            if (!divmod(x, y, q, r)) rt.throwError("RangeError", "Division by zero");
            out = op == Op::Div ? q : r;
            break;
        }
        case Op::Exp: {
            if (y.neg) rt.throwError("RangeError", "Exponent must be non-negative");
            if (y.mag.size() > 1 && bitLength(x) > 1) rt.throwError("RangeError", "Maximum BigInt size exceeded");
            uint64_t e = y.mag.empty() ? 0 : y.mag[0];
            if (bitLength(x) > 1 && static_cast<double>(e) * static_cast<double>(bitLength(x)) > kMaxBits) rt.throwError("RangeError", "Maximum BigInt size exceeded");
            Big base = x, acc = fromInt64(1);
            if (y.mag.size() > 1) {   // base is 0, 1 or -1
                const bool odd = y.mag[0] & 1;
                out = x.isZero() ? Big{} : (x.neg && !odd) ? fromInt64(1) : x;
                break;
            }
            while (e) {
                if (e & 1) acc = mul(acc, base);
                e >>= 1;
                if (e) base = mul(base, base);
            }
            out = acc;
            break;
        }
        case Op::Shl: case Op::Shr: {
            if (y.mag.size() > 2 || bitLength(y) > 62) {
                if ((op == Op::Shl) != y.neg) rt.throwError("RangeError", "Maximum BigInt size exceeded");
                out = x.neg ? fromInt64(-1) : Big{};
                break;
            }
            int64_t n = toInt64(y);
            if (op == Op::Shr) n = -n;
            if (n > 0 && bitLength(x) + static_cast<uint64_t>(n) > kMaxBits && !x.isZero()) rt.throwError("RangeError", "Maximum BigInt size exceeded");
            out = shiftLeft(x, n);
            break;
        }
        case Op::UShr: rt.throwError("TypeError", "BigInts have no unsigned right shift: use >> instead");
        case Op::BitAnd: out = bitAnd(x, y); break;
        case Op::BitOr: out = bitOr(x, y); break;
        case Op::BitXor: out = bitXor(x, y); break;
        default: rt.throwError("TypeError", "not an operator for BigInts");
    }
    if (bitLength(out) > kMaxBits) rt.throwError("RangeError", "Maximum BigInt size exceeded");
    return Value::bigint(JSString::make(encode(out)));
}

double jsPow(double x, double y) {
    if (std::isnan(y)) return std::nan("");
    if (y == 0) return 1;
    if ((x == 1 || x == -1) && std::isinf(y)) return std::nan("");
    return std::pow(x, y);
}

}  // namespace

Value Interpreter::binaryOpSlow(Op op, const Value& l, const Value& r) {
    // Two numbers compared: the loop condition, each time round.
    if (l.isNumber() && r.isNumber()) {
        const double x = l.asNumber(), y = r.asNumber();
        switch (op) {
            case Op::Lt: return Value::boolean(x < y);
            case Op::Gt: return Value::boolean(x > y);
            case Op::Le: return Value::boolean(x <= y);
            case Op::Ge: return Value::boolean(x >= y);
            case Op::Eq: case Op::StrictEq: return Value::boolean(x == y);
            case Op::Ne: case Op::StrictNe: return Value::boolean(x != y);
            case Op::Add: return Value::number(x + y);
            case Op::Sub: return Value::number(x - y);
            case Op::Mul: return Value::number(x * y);
            case Op::Div: return Value::number(x / y);
            case Op::BitAnd: case Op::BitOr: case Op::BitXor: case Op::Shl: case Op::Shr: case Op::UShr: {
                // Both within 64-bit integers (all but huge ones): wrapped as ToInt32 does.
                if (!(x > -9.2e18 && x < 9.2e18 && y > -9.2e18 && y < 9.2e18)) break;
                const auto a = static_cast<uint32_t>(static_cast<int64_t>(x));
                const auto b = static_cast<uint32_t>(static_cast<int64_t>(y));
                switch (op) {
                    case Op::BitAnd: return Value::number(static_cast<int32_t>(a & b));
                    case Op::BitOr: return Value::number(static_cast<int32_t>(a | b));
                    case Op::BitXor: return Value::number(static_cast<int32_t>(a ^ b));
                    case Op::Shl: return Value::number(static_cast<int32_t>(a << (b & 31)));
                    case Op::Shr: return Value::number(static_cast<int32_t>(a) >> (b & 31));
                    default: return Value::number(a >> (b & 31));
                }
            }
            default: break;
        }
    }
    switch (op) {
        case Op::Add: {
            if (l.isNumber() && r.isNumber()) return Value::number(l.asNumber() + r.asNumber());
            if (l.isString() && r.isString()) {
                // (t + "": t itself. Babel's helper makes each key it sets a string so, and
                // the same string is found again at once.)
                if (r.stringView().empty()) return l;
                if (l.stringView().empty()) return r;
                if (l.asString().size() + r.asString().size() > (1u << 29)) rt_.throwError("RangeError", "string too long");
                return Value::string(l.asString() + r.asString());
            }
            const Value pl = rt_.toPrimitive(l), pr = rt_.toPrimitive(r);
            if (pl.isString() || pr.isString()) {
                const JSString a = rt_.toString(pl), b = rt_.toString(pr);
                if (a->size() + b->size() > (1u << 29)) rt_.throwError("RangeError", "string too long");
                return Value::string(*a + *b);
            }
            if (pl.isBigInt() || pr.isBigInt()) return bigintOp(rt_, op, pl, pr);
            return Value::number(rt_.toNumber(pl) + rt_.toNumber(pr));
        }
        case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod: case Op::Exp: case Op::Shl: case Op::Shr: case Op::UShr:
        case Op::BitAnd: case Op::BitOr: case Op::BitXor: {
            // ToNumeric each side once: numbers, or BigInts (which only meet BigInts).
            Value a = l, b = r;
            if (!a.isNumber()) {
                a = rt_.toPrimitive(a, "number");
                if (!a.isBigInt()) a = Value::number(rt_.toNumber(a));
            }
            if (!b.isNumber()) {
                b = rt_.toPrimitive(b, "number");
                if (!b.isBigInt()) b = Value::number(rt_.toNumber(b));
            }
            if (a.isBigInt() || b.isBigInt()) return bigintOp(rt_, op, a, b);
            const double x = a.asNumber(), y = b.asNumber();
            switch (op) {
                case Op::Sub: return Value::number(x - y);
                case Op::Mul: return Value::number(x * y);
                case Op::Div: return Value::number(x / y);
                case Op::Mod: {
                    // Whole numbers, the usual case, without fmod: the result has the
                    // dividend's sign, a zero one too (-4 % 2 is -0).
                    if (x > -9.0e15 && x < 9.0e15 && y > -9.0e15 && y < 9.0e15 && y != 0) {
                        const auto a = static_cast<int64_t>(x), b = static_cast<int64_t>(y);
                        if (static_cast<double>(a) == x && static_cast<double>(b) == y) {
                            const int64_t r = a % b;
                            return Value::number(r == 0 && std::signbit(x) ? -0.0 : static_cast<double>(r));
                        }
                    }
                    return Value::number(std::fmod(x, y));
                }
                case Op::Exp: return Value::number(jsPow(x, y));
                case Op::Shl: return Value::number(static_cast<int32_t>(static_cast<uint32_t>(rt_.toInt32(a)) << (rt_.toUint32(b) & 31)));
                case Op::Shr: return Value::number(rt_.toInt32(a) >> (rt_.toUint32(b) & 31));
                case Op::UShr: return Value::number(rt_.toUint32(a) >> (rt_.toUint32(b) & 31));
                case Op::BitAnd: return Value::number(rt_.toInt32(a) & rt_.toInt32(b));
                case Op::BitOr: return Value::number(rt_.toInt32(a) | rt_.toInt32(b));
                default: return Value::number(rt_.toInt32(a) ^ rt_.toInt32(b));
            }
        }
        case Op::Eq: return Value::boolean(rt_.looseEquals(l, r));
        case Op::Ne: return Value::boolean(!rt_.looseEquals(l, r));
        case Op::StrictEq: return Value::boolean(Runtime::strictEquals(l, r));
        case Op::StrictNe: return Value::boolean(!Runtime::strictEquals(l, r));
        case Op::Lt: return Value::boolean(lessThan(rt_, l, r, true) == 1);
        case Op::Gt: return Value::boolean(lessThan(rt_, r, l, false) == 1);
        case Op::Le: { const int c = lessThan(rt_, r, l, false); return Value::boolean(c == 0); }
        case Op::Ge: { const int c = lessThan(rt_, l, r, true); return Value::boolean(c == 0); }
        case Op::In: {
            if (!r.isObject()) rt_.throwError("TypeError", "'in' needs an object on its right");
            return Value::boolean(rt_.has(r.asObject(), rt_.toPropertyKey(l)));
        }
        case Op::InstanceOf: {
            if (!r.isObject()) rt_.throwError("TypeError", "the right side of instanceof isn't an object");
            const Value custom = rt_.get(r, PropertyKey(rt_.sym_has_instance));
            if (!custom.isNullish()) return Value::boolean(rt_.toBoolean(rt_.call(custom, r, std::span<const Value>(&l, 1))));
            if (!rt_.isCallable(r)) rt_.throwError("TypeError", "the right side of instanceof isn't callable");
            Object* f = r.asObject();
            while (f->bound()) f = f->bound()->target;
            if (!l.isObject()) return Value::boolean(false);
            const Value proto = rt_.get(Value::object(f), u"prototype");
            if (!proto.isObject()) rt_.throwError("TypeError", "the function's prototype isn't an object");
            WayUp up{rt_};
            for (Object* o = rt_.getPrototypeOf(l.asObject()); o; o = rt_.aboveForInstance(up.from(o)))
                if (o == proto.asObject()) return Value::boolean(true);
            return Value::boolean(false);
        }
        default: rt_.throwError("SyntaxError", "unknown operator");
    }
}

Value Interpreter::evalTemplate(Node* n, Env* env, bool strict) {
    std::u16string out;
    for (size_t i = 0; i < n->kids.size(); ++i) {
        if (i % 2 == 0) out += n->kids[i]->str;
        else {
            const Value v = eval(n->kids[i], env, strict);
            if (v.isSymbol()) rt_.throwError("TypeError", "can't convert a symbol to a string");
            out += *rt_.toString(v);
        }
    }
    return Value::string(std::move(out));
}

// Whether a cached strings array was made for this template's text.
static bool sameTemplate(Runtime& rt, Object* strings, const Node* t) {
    const Value raw = rt.get(Value::object(strings), u"raw");
    if (!raw.isObject()) return false;
    size_t i = 0;
    for (size_t k = 0; k < t->kids.size(); k += 2, ++i) {
        const Value v = rt.get(raw, PropertyKey(utf16(std::to_string(i))));
        if (!v.isString() || v.asString() != t->kids[k]->str2) return false;
    }
    return true;
}

// What a tag is given first: the texts of its template `t`, the same array each time.
Object* Interpreter::tagStrings(const Node* t) {
    if (const auto it = rt_.template_objects.find(t); it != rt_.template_objects.end() && sameTemplate(rt_, it->second, t)) return it->second;
    // First time here (or a freed program's node address, reused).
    std::vector<Value> cooked, raw, kept;
    TempRoots roots(rt_, kept);
    for (size_t i = 0; i < t->kids.size(); i += 2) {
        cooked.push_back((t->kids[i]->flags & kOptional) ? Value::undefined() : Value::string(t->kids[i]->str));
        raw.push_back(Value::string(t->kids[i]->str2));
    }
    Object* strings = rt_.newArray(std::move(cooked));
    kept.push_back(Value::object(strings));
    strings->define(u"raw", {Value::object(rt_.newArray(std::move(raw))), nullptr, nullptr, 0});
    rt_.template_objects[t] = strings;
    return strings;
}

Value Interpreter::evalTagged(Node* n, Env* env, bool strict) {
    Value this_value;
    Value fn;
    std::vector<Value> args;
    TempRoots roots(rt_, args);
    // (As evalCall's: (o?.f)`x` and super.f`x` on their object too.)
    Node* const callee = n->a->kind == N::OptionalChain && n->a->a->kind == N::Member ? n->a->a : n->a;
    if (callee->kind == N::Member && callee->a->kind == N::Super) {
        this_value = thisValue(env);
        fn = rt_.get(superObject(env), memberKey(callee, env, strict), this_value);
    } else if (callee->kind == N::Member) {
        this_value = eval(callee->a, env, strict);
        if (callee != n->a && (cut_ || ((callee->flags & kOptional) && this_value.isNullish()))) {
            cut_ = false;
            this_value = Value::undefined();
        } else {
            fn = rt_.get(this_value, memberKey(callee, env, strict));
        }
    } else {
        fn = eval(callee, env, strict);
    }
    Node* t = n->b;
    args.push_back(Value::object(tagStrings(t)));
    for (size_t i = 1; i < t->kids.size(); i += 2) args.push_back(eval(t->kids[i], env, strict));
    return rt_.call(fn, this_value, args);
}

Value Interpreter::evalArray(Node* n, Env* env, bool strict) {
    std::vector<Value> items;
    items.reserve(n->kids.size());
    TempRoots roots(rt_, items);
    for (Node* k : n->kids) {
        if (k->kind == N::Hole) items.push_back(Value::empty());
        else if (k->kind == N::Spread) {
            const std::vector<Value> spread = rt_.iterateToList(eval(k->a, env, strict));
            items.insert(items.end(), spread.begin(), spread.end());
        } else {
            items.push_back(eval(k, env, strict));
        }
    }
    return Value::object(rt_.newArray(std::move(items)));
}

Value Interpreter::evalObject(Node* n, Env* env, bool strict) {
    Object* o = rt_.newObject();
    for (Node* p : n->kids) {
        if (p->flags & kSpreadProp) {
            const Value src = eval(p->b, env, strict);
            if (src.isNullish()) continue;
            Object* so = rt_.toObject(src);
            for (const PropertyKey& k : rt_.ownPropertyKeys(so)) {
                Property prop;
                if (!rt_.getOwnProperty(so, k, prop) || !(prop.flags & kEnumerable)) continue;
                o->define(k, {rt_.get(so, k, src)});
            }
            continue;
        }
        const PropertyKey key = (p->flags & kComputed) ? rt_.toPropertyKey(eval(p->a, env, strict)) : PropertyKey(p->str);
        if (p->flags & (kGetter | kSetter)) {
            Object* fn = makeFunction(p->fn, env, o);
            Property* existing = o->own(key);
            Property prop = existing && (existing->flags & kAccessor) ? *existing : Property{Value::undefined(), nullptr, nullptr, kEnumerable | kConfigurable | kAccessor};
            if (p->flags & kGetter) prop.getter = fn;
            else prop.setter = fn;
            o->define(key, prop);
            continue;
        }
        if (p->flags & kMethodProp) {
            o->define(key, {Value::object(makeFunction(p->fn, env, o))});
            continue;
        }
        if (!(p->flags & kComputed) && p->str == u"__proto__" && !(p->flags & kShorthand)) {
            const Value v = eval(p->b, env, strict);
            if (v.isObject()) o->prototype = v.asObject();
            else if (v.isNull()) o->prototype = nullptr;
            continue;
        }
        Value v = eval(p->b, env, strict);
        if (v.isObject() && v.asObject()->code && (p->flags & kComputed)) {
            // `[key]: function () {}` takes the key as its name.
            Property* nm = v.asObject()->own(u"name");
            if (nm && nm->value.isString() && nm->value.asString().empty())
                nm->value = Value::string(key.isSymbol() ? u"[" + key.symbol->description + u"]" : key.name.get());
        }
        o->define(key, {v});
    }
    return Value::object(o);
}

Value Interpreter::evalCall(Node* n, Env* env, bool strict) {
    Node* callee = n->a;
    Value this_value = Value::undefined();
    Value fn;
    if (callee->kind == N::Super) {
        // super(...): the parent constructor makes `this`.
        Env* f = functionEnv(env);
        while (f && !f->function && f->outer) f = functionEnv(f->outer);
        if (!f || !f->function || !f->function->derived) rt_.throwError("SyntaxError", "super() is only allowed in a derived class's constructor");
        if (f->this_initialized) rt_.throwError("ReferenceError", "super() was already called");
        Object* parent = f->function->prototype;
        const std::vector<Value> args = evalArgs(n->kids, env, strict);
        const Value result = rt_.construct(Value::object(parent), args, f->new_target);
        f->this_value = result;
        f->this_initialized = true;
        // This class's own fields, now there's an object for them.
        FunctionInfo* info = f->function->code->info;
        Object* obj = result.asObject();
        for (Node* field : info->fields) {
            Env* fenv = fieldEnv(f->function, result);
            const PropertyKey key = (field->flags & kComputed) ? rt_.toPropertyKey(eval(field->a, fenv, true)) : PropertyKey(field->str);
            const Value v = field->b ? eval(field->b, fenv, true) : Value::undefined();
            defineField(obj, key, v);
        }
        return result;
    }
    if (callee->kind == N::Member) {
        if (callee->a->kind == N::Super) {
            this_value = thisValue(env);
            fn = rt_.get(superObject(env), memberKey(callee, env, strict), this_value);
        } else {
            this_value = eval(callee->a, env, strict);
            if (cut_) return Value::undefined();
            here(callee);   // (evaluating it may have run another program)
            if ((callee->flags & kOptional) && this_value.isNullish()) return cutShort();
            fn = rt_.get(this_value, memberKey(callee, env, strict));
        }
    } else if (callee->kind == N::OptionalChain && callee->a->kind == N::Member && callee->a->a->kind != N::Super) {
        // (a?.b)(): called on a, as a?.b() is. (With no a there's nothing to call: an error, that.)
        Node* m = callee->a;
        this_value = eval(m->a, env, strict);
        if (cut_ || ((m->flags & kOptional) && this_value.isNullish())) {
            cut_ = false;
            this_value = Value::undefined();
        } else {
            here(m);
            fn = rt_.get(this_value, memberKey(m, env, strict));
        }
    } else if (callee->kind == N::Identifier && !(callee->flags & kParenthesized) && cachedBinding(env, callee)) {
        fn = eval(callee, env, strict);   // where it was last time: no with statement's
    } else if (callee->kind == N::Identifier && !(callee->flags & kParenthesized)) {
        // A name a with statement's object supplies: called as its method.
        Object* with = nullptr;
        if (!findBinding(env, callee->str, nullptr, nullptr, &with) && with) {
            this_value = Value::object(with);
            fn = rt_.get(this_value, PropertyKey(callee->str));
        } else {
            fn = eval(callee, env, strict);
        }
    } else {
        fn = eval(callee, env, strict);
    }
    if (cut_) return Value::undefined();
    if ((n->flags & kOptional) && fn.isNullish()) return cutShort();
    const std::vector<Value> args = evalArgs(n->kids, env, strict);
    // eval(...) by that name, meaning the real eval: code in this very scope.
    if (callee->kind == N::Identifier && callee->str == u"eval" && fn.isObject() && fn.asObject() == rt_.eval_function) {
        if (args.empty() || !args[0].isString()) return args.empty() ? Value::undefined() : args[0];
        return evalCode(rt_, args[0].asString(), env, strict, true);
    }
    if (!rt_.isCallable(fn)) {
        std::string what = callee->kind == N::Identifier ? utf8(callee->str)
                           : callee->kind == N::Member && !(callee->flags & kComputed) ? utf8(callee->str) : std::string("expression");
        rt_.throwError("TypeError", what + " is not a function");
    }
    return rt_.call(fn, this_value, args);
}

Value Interpreter::evalNew(Node* n, Env* env, bool strict) {
    const Value fn = eval(n->a, env, strict);
    const std::vector<Value> args = evalArgs(n->kids, env, strict);
    if (!rt_.isConstructor(fn)) {
        std::string what = n->a->kind == N::Identifier ? utf8(n->a->str) : n->a->kind == N::Member && !(n->a->flags & kComputed) ? utf8(n->a->str) : "expression";
        rt_.throwError("TypeError", what + " is not a constructor");
    }
    return rt_.construct(fn, args);
}

Value Interpreter::evalUnary(Node* n, Env* env, bool strict) {
    switch (n->op) {
        case Op::TypeOf: {
            if (n->a->kind == N::Identifier) {
                // typeof an undeclared name is "undefined", not an error.
                Object* with = nullptr;
                if (!findBinding(env, n->a->str, nullptr, nullptr, &with) && !with && !rt_.has(globalObject(env), n->a->str))
                    return Value::string(u"undefined");
            }
            return rt_.typeOf(eval(n->a, env, strict));
        }
        case Op::Delete: {
            Node* t = n->a;
            if (t->kind == N::OptionalChain) t = t->a;
            if (t->kind == N::Member) {
                if (t->a->kind == N::Super) rt_.throwError("ReferenceError", "can't delete a super property");
                // In a chain the base can short-circuit too (delete a?.b.c with a nullish):
                // then nothing is deleted, and that's true. (Uncaught, it ended the browser.)
                const Value base = eval(t->a, env, strict);
                if (cut_) {
                    cut_ = false;
                    return Value::boolean(true);
                }
                if ((t->flags & kOptional) && base.isNullish()) return Value::boolean(true);
                const PropertyKey key = memberKey(t, env, strict);
                Object* o = rt_.toObject(base);
                const bool ok = rt_.deleteProperty(o, key);
                if (!ok && strict) rt_.throwError("TypeError", "can't delete property '" + shownKey(key) + "'");
                return Value::boolean(ok);
            }
            if (t->kind == N::Identifier) {
                Object* with = nullptr;
                if (findBinding(env, t->str, nullptr, nullptr, &with)) return Value::boolean(false);
                if (with) return Value::boolean(rt_.deleteProperty(with, t->str));
                Object* g = globalObject(env);
                return Value::boolean(rt_.deleteProperty(g, t->str));
            }
            eval(t, env, strict);
            return Value::boolean(true);
        }
        case Op::Void: eval(n->a, env, strict); return Value::undefined();
        case Op::Not: return Value::boolean(!rt_.toBoolean(eval(n->a, env, strict)));
        case Op::Neg: case Op::BitNot: {
            Value v = eval(n->a, env, strict);
            if (!v.isNumber()) v = rt_.toPrimitive(v, "number");
            if (v.isBigInt()) {
                const bigint::Big x = bigint::decode(v.bigintDigits());
                return Value::bigint(JSString::make(bigint::encode(n->op == Op::Neg ? bigint::negate(x) : bigint::bitNot(x))));
            }
            if (n->op == Op::Neg) return Value::number(-rt_.toNumber(v));
            return Value::number(~rt_.toInt32(v));
        }
        case Op::Plus: return Value::number(rt_.toNumber(eval(n->a, env, strict)));   // a BigInt throws, as unary + must
        default: rt_.throwError("SyntaxError", "unknown unary operator");
    }
}

Value Interpreter::evalUpdate(Node* n, Env* env, bool strict) {
    Node* t = n->a;
    const double delta = n->op == Op::Inc ? 1 : -1;
    // ToNumeric: a number, or a BigInt that steps by 1n.
    const auto step = [&](const Value& current, Value& old_numeric) {
        Value v = current.isNumber() ? current : rt_.toPrimitive(current, "number");
        if (v.isBigInt()) {
            old_numeric = v;
            const bigint::Big x = bigint::decode(v.bigintDigits());
            return Value::bigint(JSString::make(bigint::encode(bigint::add(x, bigint::fromInt64(n->op == Op::Inc ? 1 : -1)))));
        }
        old_numeric = Value::number(rt_.toNumber(v));
        return Value::number(old_numeric.asNumber() + delta);
    };
    Value old;
    if (t->kind == N::Identifier) {
        // A number variable found where it was last time: stepped where it is.
        if (Binding* b = cachedBinding(env, t); b && b->initialized && b->is_mutable && b->value.isNumber()) {
            const double was = b->value.asNumber();
            b->value = Value::number(was + delta);
            return Value::number((n->flags & kPrefix) ? was + delta : was);
        }
        const Value now = step(lookup(env, t->str, nameHash(t), &nameKey(t), t), old);
        assignName(env, t->str, now, strict, t);
        return (n->flags & kPrefix) ? now : old;
    }
    const Value base = t->a->kind == N::Super ? thisValue(env) : eval(t->a, env, strict);
    const PropertyKey key = memberKey(t, env, strict);
    const Value now = step(t->a->kind == N::Super ? rt_.get(superObject(env), key, base) : rt_.get(base, key), old);
    rt_.set(base, key, now, strict);
    return (n->flags & kPrefix) ? now : old;
}

Value Interpreter::evalAssign(Node* n, Env* env, bool strict) {
    Node* t = n->a;
    if (n->op == Op::None) {
        if (t->kind == N::Identifier) {
            // Resolve the name first: a TDZ name errs before the value is computed.
            const Value v = eval(n->b, env, strict);
            assignName(env, t->str, v, strict, t);
            return v;
        }
        if (t->kind == N::Member) {
            const Value base = t->a->kind == N::Super ? thisValue(env) : eval(t->a, env, strict);
            // An array's element by a number, there already: set where it is.
            if ((t->flags & kComputed) && t->a->kind != N::Super && base.isObject() && base.asObject()->cls == ObjectClass::Array) {
                const Value k = eval(t->b, env, strict);
                if (k.isNumber()) {
                    const Value v = eval(n->b, env, strict);
                    Object* o = base.asObject();
                    const double d = k.asNumber();
                    if (o->extensible && d >= 0 && d < static_cast<double>(o->elements.size())) {
                        const auto i = static_cast<size_t>(d);
                        if (static_cast<double>(i) == d && !o->elements[i].isEmpty()) {
                            o->elements[i] = v;
                            return v;
                        }
                    }
                    rt_.set(base, rt_.toPropertyKey(k), v, strict);
                    return v;
                }
                const PropertyKey key = rt_.toPropertyKey(k);
                const Value v = eval(n->b, env, strict);
                rt_.set(base, key, v, strict);
                return v;
            }
            const PropertyKey key = memberKey(t, env, strict);
            const Value v = eval(n->b, env, strict);
            if (t->a->kind == N::Super) {
                rt_.set(superObject(env), key, v, base);
                return v;
            }
            rt_.set(base, key, v, strict);
            return v;
        }
        const Value v = eval(n->b, env, strict);
        assignPattern(t, v, env, strict);
        return v;
    }
    // s += "...", s a variable whose string nothing else holds: appended where it is, the
    // string growing as a buffer does, instead of copied whole each time (building HTML a
    // piece at a time was quadratic: half of a React server render was copying).
    if (n->op == Op::Add && t->kind == N::Identifier) {
        Env* where = nullptr;
        Object* with = nullptr;
        Binding* b = findBinding(env, t->str, &where, nullptr, &with);
        if (b && !with && b->is_mutable && b->initialized && !b->function_name && b->value.isString()) {
            Value old = b->value;   // read before the right side is (it may change the variable)
            const Value r = eval(n->b, env, strict);
            // (Evaluating the right side can't have moved the binding: entries never move.)
            if (r.isString() && b->value.isString() && b->value.sameString(old)) {
                old = Value();
                if (b->value.stringUnshared()) {
                    const std::u16string& add = r.asString();
                    std::u16string& mine = b->value.mutableString();
                    if (mine.size() + add.size() > (1u << 29)) rt_.throwError("RangeError", "string too long");
                    if (&mine == &add) mine += std::u16string(add);   // s += s
                    else mine += add;
                    return b->value;
                }
                old = b->value;
            }
            const Value v = binaryOp(Op::Add, old, r);
            assignName(env, t->str, v, strict, t);
            return v;
        }
        // A script's top-level var: the global object's property, appended to the same
        // way (`html += row` in a loop at the top of a page's script copied all of html
        // each time round: quadratic). Found again after the right side, which may have
        // made globals and moved the properties.
        if (!b && !with) {
            Object* g = globalObject(env);
            const PropertyKey& key = nameKey(t);
            const auto appendable = [&]() -> Property* {
                if (g->cls == ObjectClass::Proxy || g->cls == ObjectClass::TypedArray || g->cls == ObjectClass::String) return nullptr;
                Property* p = g->own(key);
                return p && !(p->flags & kAccessor) && (p->flags & kWritable) && p->value.isString() ? p : nullptr;
            };
            if (Property* p = appendable()) {
                Value old = p->value;
                const Value r = eval(n->b, env, strict);
                Property* q = appendable();
                if (r.isString() && q && q->value.sameString(old)) {
                    old = Value();
                    if (q->value.stringUnshared()) {
                        const std::u16string& add = r.asString();
                        std::u16string& mine = q->value.mutableString();
                        if (mine.size() + add.size() > (1u << 29)) rt_.throwError("RangeError", "string too long");
                        if (&mine == &add) mine += std::u16string(add);
                        else mine += add;
                        return q->value;
                    }
                    old = q->value;
                }
                const Value v = binaryOp(Op::Add, old, r);
                assignName(env, t->str, v, strict, t);
                return v;
            }
        }
    }
    // Compound: read, operate, write. &&=, ||= and ??= only write when they must.
    Value base;
    PropertyKey key;
    Value old;
    if (t->kind == N::Identifier) {
        old = lookup(env, t->str, nameHash(t), &nameKey(t), t);
    } else if ((t->flags & kComputed) && t->a->kind != N::Super) {
        base = eval(t->a, env, strict);
        const Value k = eval(t->b, env, strict);
        // An array's element by a number, there already (a hash's `w[i] ^= x`): read and
        // written where it is, not by a key made of the number's digits.
        const bool logical = n->op == Op::And || n->op == Op::Or || n->op == Op::Nullish;
        if (!logical && k.isNumber() && base.isObject() && base.asObject()->cls == ObjectClass::Array) {
            Object* o = base.asObject();
            const double d = k.asNumber();
            if (d >= 0 && d < static_cast<double>(o->elements.size())) {
                const auto i = static_cast<size_t>(d);
                if (static_cast<double>(i) == d && !o->elements[i].isEmpty()) {
                    const Value was = o->elements[i];
                    const Value r = eval(n->b, env, strict);
                    const Value v = binaryOp(n->op, was, r);
                    // (The right side may have shrunk the array, or frozen it.)
                    if (o->extensible && i < o->elements.size() && !o->elements[i].isEmpty()) o->elements[i] = v;
                    else rt_.set(base, rt_.toPropertyKey(k), v, strict);
                    return v;
                }
            }
        }
        key = rt_.toPropertyKey(k);
        old = rt_.get(base, key);
    } else {
        base = eval(t->a, env, strict);
        key = memberKey(t, env, strict);
        old = rt_.get(base, key);
    }
    const auto write = [&](const Value& v) {
        if (t->kind == N::Identifier) assignName(env, t->str, v, strict, t);
        else rt_.set(base, key, v, strict);
        return v;
    };
    if (n->op == Op::And) return rt_.toBoolean(old) ? write(eval(n->b, env, strict)) : old;
    if (n->op == Op::Or) return rt_.toBoolean(old) ? old : write(eval(n->b, env, strict));
    if (n->op == Op::Nullish) return old.isNullish() ? write(eval(n->b, env, strict)) : old;
    const Value r = eval(n->b, env, strict);
    return write(binaryOp(n->op, old, r));
}

}  // namespace fbx::xweb::js
