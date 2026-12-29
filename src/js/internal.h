#pragma once

#include <cstddef>

// What the interpreter and the built-ins share. Internal to the engine.

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ast.h"
#include "xweb/js.h"

namespace fbx::xweb::js {

struct Binding {
    Value value;
    bool is_mutable = true;
    bool initialized = true;
    bool function_name = false;   // a named function expression's own name: sloppy writes are ignored
    // A module's import: a live view of `import_name` in another module's scope.
    Env* import_env = nullptr;
    std::u16string import_name;
};

// A scope's names. Most scopes hold a handful, found by a scan of stored hashes; a
// scope that grows past that gets an open-addressing index. Entries never move once made: a Binding* stays good while
// its scope lives, whatever is declared after it. A name is hashed once per lookup,
// however many scopes the lookup walks (find with the hash).
class VarMap {
public:
    struct Entry {
        std::u16string first;
        Binding second;
    };
    struct Slot {
        Entry e;
        size_t h = 0;
        uint32_t pos = 0;   // its place in the order names were made
    };

    [[nodiscard]] static size_t hashOf(std::u16string_view s) noexcept {
        size_t h = 1469598103934665603ull;
        for (const char16_t c : s) h = (h ^ c) * 1099511628211ull;
        return h;
    }

    VarMap() = default;
    VarMap(const VarMap& o) { *this = o; }
    VarMap& operator=(const VarMap& o) {
        if (this == &o) return *this;
        chunk_.reset();
        chunk_cap_ = chunk_used_ = 0;
        extra_.clear();
        index_.clear();
        reserve(o.size());
        for (size_t i = 0; i < o.size(); ++i) {
            const Slot* t = o.slot(i);
            add(t->e.first, t->h).second = t->e.second;
        }
        return *this;
    }

    [[nodiscard]] Entry* find(const std::u16string& name, size_t h) noexcept {
        if (index_.empty()) {
            for (uint32_t i = 0; i < chunk_used_; ++i)
                if (chunk_[i].h == h && chunk_[i].e.first == name) return &chunk_[i].e;
            for (const auto& t : extra_)
                if (t->h == h && t->e.first == name) return &t->e;
            return nullptr;
        }
        const size_t mask = index_.size() - 1;
        for (size_t i = h & mask;; i = (i + 1) & mask) {
            Slot* t = index_[i];
            if (!t) return nullptr;
            if (t->h == h && t->e.first == name) return &t->e;
        }
    }
    [[nodiscard]] Entry* find(const std::u16string& name) noexcept { return find(name, hashOf(name)); }
    // The name made pos-th, if that's this one (a cached lookup's check).
    [[nodiscard]] Entry* at(uint32_t pos, size_t h, const std::u16string& name) noexcept {
        if (pos >= size()) return nullptr;
        // (The hash and length: a 64-bit hash of a name at the very place another was is
        // as good as the name, and this is every cached lookup.)
        Slot* t = slot(pos);
        return t->h == h && t->e.first.size() == name.size() ? &t->e : nullptr;
    }
    // The name made pos-th, unchecked: a compiled function's own scope, whose names it
    // made itself in a known order (vm.cc).
    [[nodiscard]] Entry* entryAt(uint32_t pos) noexcept { return &slot(pos)->e; }
    // Where an entry find gave is in that order.
    [[nodiscard]] static uint32_t posOf(const Entry* e) noexcept {
        return reinterpret_cast<const Slot*>(reinterpret_cast<const char*>(e) - offsetof(Slot, e))->pos;
    }
    [[nodiscard]] size_t count(const std::u16string& name) noexcept { return find(name) ? 1 : 0; }

    Binding& operator[](const std::u16string& name) {
        const size_t h = hashOf(name);
        if (Entry* e = find(name, h)) return e->second;
        return add(name, h).second;
    }
    // The same, the name's hash known.
    Binding& bind(const std::u16string& name, size_t h) {
        if (Entry* e = find(name, h)) return e->second;
        return add(name, h).second;
    }
    // Empty again, its reserved block kept for the next scope made in it.
    void recycle() {
        for (uint32_t i = 0; i < chunk_used_; ++i) {
            chunk_[i].e.first.clear();
            chunk_[i].e.second = Binding{};
        }
        chunk_used_ = 0;
        extra_.clear();
        index_.clear();
    }

    [[nodiscard]] size_t size() const noexcept { return chunk_used_ + extra_.size(); }
    // Room for n names in one block, made before the first: a call's scope is one
    // allocation, not one per name.
    void reserve(size_t n) {
        if (size() == 0 && n > chunk_cap_) {
            chunk_ = std::make_unique<Slot[]>(n);
            chunk_cap_ = static_cast<uint32_t>(n);
        }
    }

    class iterator {
    public:
        iterator(VarMap* m, size_t i) : m_(m), i_(i) {}
        Entry& operator*() const { return m_->slot(i_)->e; }
        iterator& operator++() { ++i_; return *this; }
        bool operator!=(const iterator& o) const { return i_ != o.i_; }
    private:
        VarMap* m_;
        size_t i_;
    };
    iterator begin() { return iterator(this, 0); }
    iterator end() { return iterator(this, size()); }

private:
    static constexpr size_t kScanMax = 8;   // beyond this, keep an index

    [[nodiscard]] Slot* slot(size_t i) const noexcept {
        return i < chunk_used_ ? &chunk_[i] : extra_[i - chunk_used_].get();
    }

    Entry& add(const std::u16string& name, size_t h) {
        Slot* t;
        if (chunk_used_ < chunk_cap_ && extra_.empty()) {
            t = &chunk_[chunk_used_++];
        } else {
            extra_.push_back(std::make_unique<Slot>());
            t = extra_.back().get();
        }
        t->e.first = name;
        t->h = h;
        t->pos = static_cast<uint32_t>(size() - 1);
        if (size() > kScanMax) {
            if (index_.size() < size() * 2) {
                size_t cap = 32;
                while (cap < size() * 4) cap *= 2;
                index_.assign(cap, nullptr);
                for (size_t i = 0; i < size(); ++i) place(slot(i));
            } else {
                place(t);
            }
        }
        return t->e;
    }
    void place(Slot* t) noexcept {
        const size_t mask = index_.size() - 1;
        size_t i = t->h & mask;
        while (index_[i]) i = (i + 1) & mask;
        index_[i] = t;
    }

    // Entries never move: the reserved block's, and each one past it in its own node.
    std::unique_ptr<Slot[]> chunk_;
    uint32_t chunk_cap_ = 0, chunk_used_ = 0;
    std::vector<std::unique_ptr<Slot>> extra_;
    std::vector<Slot*> index_;
};

struct Env : Cell {
    explicit Env(Env* o) : outer(o) { cell_kind = Kind::Env; }
    // As new, to be made again (an owned scope's, from Runtime::env_pool): its names'
    // block kept.
    void reuse(Env* o) {
        outer = o;
        vars.recycle();
        is_function = false;
        this_value = Value();
        this_initialized = true;
        function = home = new_target = global_object = with_object = nullptr;
        eval_vars = field_init = false;
    }
    [[nodiscard]] size_t cellSize() const noexcept override { return sizeof(Env); }
    Env* outer;
    VarMap vars;
    // A function's own: what `this`, `super` and `new.target` mean inside it.
    bool is_function = false;
    Value this_value;
    bool this_initialized = true;
    Object* function = nullptr;
    Object* home = nullptr;
    Object* new_target = nullptr;
    // The global scope's: its var names are the global object's properties.
    Object* global_object = nullptr;
    // A with statement's: its names are this object's properties (it has no vars).
    Object* with_object = nullptr;
    // A direct eval declared vars in it: names past it may now be found in it.
    bool eval_vars = false;
    // A class field's initializer: new.target (undefined) and super.x for an eval in it.
    bool field_init = false;
};

struct FunctionData {
    FunctionInfo* info = nullptr;
    Env* closure = nullptr;
    Object* home = nullptr;          // a method's object, for super
    std::shared_ptr<Program> program;   // keeps the tree alive
    Object* class_fields_home = nullptr;
};

// Runs a script function's body in the environment a call prepared (runtime.cc): for a
// generator's or async function's coroutine.
Value runFunctionBody(Runtime& rt, Object* f, Env* env);
struct Coroutine;
Value runVmCoroutineBody(Runtime& rt, Coroutine& co);
// An async function's or generator's call, its body the VM's (async.cc).
Value startVmCoroutine(Runtime& rt, Object* f, const Value& this_value, std::span<const Value> args);

// yield, yield* and await, from the interpreter (async.cc).
Value generatorYield(Runtime& rt, const Value& v);
Value generatorDelegate(Runtime& rt, const Value& iterable);
Value awaitValue(Runtime& rt, const Value& v);
// A generator or async function's call, once its environment is ready (async.cc).
Value startCoroutineFunction(Runtime& rt, Object* f, Env* env);
Value rejectedPromise(Runtime& rt, const Value& reason);

// A BigInt's value as the nearest number, for Number(1n) (bigint_builtins.cc).
double bigintToNumber(const Value& v);

// On the way up from object to prototype: a proxy may be above its own target, and then there's
// no end to it. (Without proxies there always is one: setPrototypeOf sees to it.)
struct WayUp {
    Runtime& rt;
    size_t proxies = 0;
    Object* from(Object* o) {
        if (o->cls == ObjectClass::Proxy && ++proxies > 100'000) rt.throwError("RangeError", "too much recursion");
        return o;
    }
};

// A proxy's internal methods (proxy.cc).
Object* proxyGetPrototypeOf(Runtime& rt, Object* p);
bool proxySetPrototypeOf(Runtime& rt, Object* p, Object* proto);
bool proxyIsExtensible(Runtime& rt, Object* p);
bool proxyPreventExtensions(Runtime& rt, Object* p);
bool proxyGetOwnProperty(Runtime& rt, Object* p, const PropertyKey& key, Property& out);
bool proxyDefineOwnProperty(Runtime& rt, Object* p, const PropertyKey& key, const Value& desc);
bool proxyHas(Runtime& rt, Object* p, const PropertyKey& key);
Value proxyGet(Runtime& rt, Object* p, const PropertyKey& key, const Value& receiver);
void defineField(Object* o, const PropertyKey& key, const Value& v);
bool proxySet(Runtime& rt, Object* p, const PropertyKey& key, const Value& v, const Value& receiver);
bool proxyDelete(Runtime& rt, Object* p, const PropertyKey& key);
std::vector<PropertyKey> proxyOwnKeys(Runtime& rt, Object* p);
Value proxyCall(Runtime& rt, Object* p, const Value& this_value, std::span<const Value> args);
Value proxyConstruct(Runtime& rt, Object* p, std::span<const Value> args, Object* new_target);

// Property descriptors (builtins.cc): an object read as one; a fresh object with only what
// a descriptor object said (ToPropertyDescriptor then FromPropertyDescriptor); a property
// as a descriptor object.
Property descriptorToProperty(Runtime& rt, const Value& desc);
Value normalizeDescriptor(Runtime& rt, const Value& desc);
Value propertyToDescriptor(Runtime& rt, const Property& p);

// Typed arrays' integer-indexed elements (typedarray.cc). A key that's a canonical
// numeric string is the typed array's business, valid index or not.
bool typedKey(const PropertyKey& key, double& index);
// A canonical array index ("0", "17"; not "01" or "4294967295"), or -1; and an index's key.
int64_t arrayIndex(const std::u16string& s);
std::u16string indexKey(uint64_t i);
size_t typedLength(const Object* ta);
bool typedValidIndex(const Object* ta, double index);
Value typedGet(const Object* ta, double index);
// The same for the common case, a number at an index it has (false: anything else, for
// the general way): what a loop over a typed array's elements does (emscripten's copy
// into its memory went through property keys at 0.7 microseconds a byte).
bool typedGetFast(const Object* ta, double index, Value& out);
bool typedSetFast(Object* ta, double index, const Value& v);
bool typedSet(Runtime& rt, Object* ta, double index, const Value& v);

// eval: direct (in the caller's scope, `env`) or indirect (the global scope); and the
// Function constructors' functions made from source (runtime.cc).
Value evalCode(Runtime& rt, const std::u16string& source, Env* env, bool strict, bool direct);
Value dynamicFunction(Runtime& rt, std::span<const Value> args, const char* kind);

// A module's scope set up, and its statements run (runtime.cc).
void instantiateModuleScope(Runtime& rt, const std::shared_ptr<Program>& prog, Env* env);
void runModuleStatements(Runtime& rt, const std::shared_ptr<Program>& prog, Env* env);

// A module's body, run in its coroutine (modules.cc).
void runModuleBody(Runtime& rt, Coroutine& co);
void markModule(void* record, std::vector<Cell*>& todo);
// import.meta for the module at this URL (modules.cc).
Object* importMeta(Runtime& rt, const std::string& url);
// import(), from the interpreter: a promise for the namespace (modules.cc).
Value dynamicImport(Runtime& rt, const Value& specifier, const std::string& referrer);

}  // namespace fbx::xweb::js
