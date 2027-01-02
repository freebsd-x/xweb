#pragma once

// Our JavaScript engine, written by hand like the rest of xweb: a lexer and parser for
// the ES2022 language, and an interpreter that walks the tree it makes, with the
// standard library's core, regular expressions, Promise, generators and async
// functions (on coroutines of their own), modules, weak collections, Date, typed arrays
// and eval. Not yet: BigInt, Proxy.

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fbx::xweb::js {

class Object;
class Symbol;
class Runtime;
struct Env;
struct Coroutine;
namespace regex { struct Program; }

// A string value's characters, shared by every value holding them. Counted, not
// collected, and not atomically: a page's script values never leave its thread.
// (Was a std::shared_ptr: 16 bytes in every Value and its copies, numbers' too.)
class JSString {
public:
    JSString() noexcept = default;
    JSString(std::nullptr_t) noexcept {}
    JSString(const JSString& o) noexcept : r_(o.r_) { if (r_) ++r_->refs; }
    JSString(JSString&& o) noexcept : r_(o.r_) { o.r_ = nullptr; }
    JSString& operator=(const JSString& o) noexcept {
        if (o.r_) ++o.r_->refs;
        release();
        r_ = o.r_;
        return *this;
    }
    JSString& operator=(JSString&& o) noexcept {
        if (this != &o) {
            release();
            r_ = o.r_;
            o.r_ = nullptr;
        }
        return *this;
    }
    ~JSString() { release(); }

    static JSString make(std::u16string s) { JSString j; j.r_ = new Rep{1, std::move(s)}; return j; }
    static JSString make() { return make(std::u16string{}); }

    // Part of another's characters, shared with it, not copied (t = t.slice(n), a tokenizer's
    // every step, copied what was left of the text each time: korail.com's CSS, 1.7 s). Its
    // own copy is made only when asked for as a std::u16string; view() and length() don't.
    static JSString slice(const JSString& from, size_t start, size_t length) {
        Rep* base = from.r_->base ? from.r_->base : from.r_;
        const size_t at = (from.r_->base ? from.r_->off : 0) + start;
        if (length < kSliceMin) return make(std::u16string(std::u16string_view(base->s).substr(at, length)));
        JSString j;
        j.r_ = new Rep{1, {}, base, static_cast<uint32_t>(at), static_cast<uint32_t>(length)};
        ++base->refs;
        return j;
    }
    static constexpr size_t kSliceMin = 256;   // shorter ones are copied: cheaper than keeping the whole alive

    [[nodiscard]] const std::u16string& operator*() const noexcept { return r_->flat(); }
    [[nodiscard]] const std::u16string* operator->() const noexcept { return &r_->flat(); }
    [[nodiscard]] const std::u16string* get() const noexcept { return r_ ? &r_->flat() : nullptr; }
    [[nodiscard]] std::u16string_view view() const noexcept { return r_ ? r_->view() : std::u16string_view(); }
    [[nodiscard]] size_t length() const noexcept { return r_ ? r_->length() : 0; }
    explicit operator bool() const noexcept { return r_ != nullptr; }
    [[nodiscard]] long use_count() const noexcept { return r_ ? static_cast<long>(r_->refs) : 0; }
    bool operator==(const JSString& o) const noexcept { return r_ == o.r_; }
    bool operator!=(const JSString& o) const noexcept { return r_ != o.r_; }

    // Where the machine code finds a string's characters (jit.cc), from its Rep on: the count
    // of its holders is first.
    struct Places {
        int32_t text, base, off, len;
    };
    static Places places() noexcept;

private:
    friend class Value;
    struct Rep {
        uint32_t refs;
        std::u16string s;
        Rep* base = nullptr;   // a slice: these of base's (always a flat one), until flattened
        uint32_t off = 0, len = 0;
        Rep(uint32_t r, std::u16string str) noexcept : refs(r), s(std::move(str)) {}
        Rep(uint32_t r, std::u16string str, Rep* b, uint32_t o, uint32_t l) noexcept : refs(r), s(std::move(str)), base(b), off(o), len(l) {}
        Rep(const Rep&) = delete;
        Rep& operator=(const Rep&) = delete;
        ~Rep() { dropBase(); }
        void dropBase() noexcept {
            if (base && --base->refs == 0) delete base;
            base = nullptr;
        }
        std::u16string& flat() noexcept {
            if (base) [[unlikely]] {
                s.assign(base->s, off, len);
                dropBase();
            }
            return s;
        }
        [[nodiscard]] std::u16string_view view() const noexcept {
            return base ? std::u16string_view(base->s).substr(off, len) : std::u16string_view(s);
        }
        [[nodiscard]] size_t length() const noexcept { return base ? len : s.size(); }
    };
    void release() noexcept {
        if (r_ && --r_->refs == 0) delete r_;
        r_ = nullptr;
    }
    Rep* r_ = nullptr;
};

// A JavaScript value.
class Value {
public:
    enum class Type : uint8_t { Undefined, Null, Boolean, Number, String, Symbol, Object, Empty, BigInt };

    // One word (NaN-boxing). A number is its double, every NaN made the one quiet NaN; the
    // rest are in the NaN space no number then has: the top 16 bits 0xFFF8-0xFFFF say
    // which, and below them a pointer (user space is under 2^47) or a boolean. Registers,
    // arrays and properties are half the size they were, and a type is one comparison.
    Value() noexcept = default;
    [[gnu::always_inline]] Value(const Value& o) noexcept : bits_(o.bits_) { if (counted()) ++rep()->refs; }
    [[gnu::always_inline]] Value(Value&& o) noexcept : bits_(o.bits_) { o.bits_ = kUndefinedBits; }
    // (Numbers, objects and the like over the same: copied, no counts to keep. The
    // interpreter's every register move is one.)
    [[gnu::always_inline]] Value& operator=(const Value& o) noexcept {
        if (!countedBits(bits_) && !countedBits(o.bits_)) [[likely]] {
            bits_ = o.bits_;
            return *this;
        }
        if (o.counted()) ++o.rep()->refs;
        release();
        bits_ = o.bits_;
        return *this;
    }
    [[gnu::always_inline]] Value& operator=(Value&& o) noexcept {
        if (this != &o) {
            if (countedBits(bits_)) release();
            bits_ = o.bits_;
            o.bits_ = kUndefinedBits;
        }
        return *this;
    }
    [[gnu::always_inline]] ~Value() { if (countedBits(bits_)) release(); }
    static Value undefined() { return {}; }
    static Value null() { return fromBits(kNullBits); }
    static Value empty() { return fromBits(tagged(kTagEmpty, 0)); }   // an array's hole
    static Value boolean(bool b) { return fromBits(tagged(kTagBoolean, b ? 1 : 0)); }
    static Value number(double d) { return fromBits(numberBits(d)); }
    static Value string(JSString s) { Value v = fromBits(tagged(kTagString, reinterpret_cast<uintptr_t>(s.r_))); s.r_ = nullptr; return v; }
    static Value string(std::u16string s);
    // A BigInt, its digits encoded (bigint.h) in the string slot.
    static Value bigint(JSString digits) { Value v = fromBits(tagged(kTagBigInt, reinterpret_cast<uintptr_t>(digits.r_))); digits.r_ = nullptr; return v; }
    static Value object(Object* o) { return fromBits(o ? tagged(kTagObject, reinterpret_cast<uintptr_t>(o)) : kNullBits); }
    static Value symbol(Symbol* s) { return fromBits(tagged(kTagSymbol, reinterpret_cast<uintptr_t>(s))); }

    // As assigning number(d) and boolean(b), in place.
    void setNumber(double d) noexcept {
        if (countedBits(bits_)) release();
        bits_ = numberBits(d);
    }
    void setBoolean(bool b) noexcept {
        if (countedBits(bits_)) release();
        bits_ = tagged(kTagBoolean, b ? 1 : 0);
    }

    [[nodiscard]] Type type() const noexcept {
        static constexpr Type kByTag[8] = {Type::Undefined, Type::Null, Type::Boolean, Type::Empty, Type::Object, Type::Symbol, Type::String, Type::BigInt};
        return bits_ < kTagBase ? Type::Number : kByTag[(bits_ >> 48) & 7];
    }
    [[nodiscard]] bool isUndefined() const noexcept { return bits_ == kUndefinedBits; }
    [[nodiscard]] bool isNull() const noexcept { return bits_ == kNullBits; }
    [[nodiscard]] bool isNullish() const noexcept { return (bits_ | (uint64_t{1} << 48)) == kNullBits; }   // (their tags differ in that bit alone)
    [[nodiscard]] bool isBoolean() const noexcept { return tag() == kTagBoolean; }
    [[nodiscard]] bool isNumber() const noexcept { return bits_ < kTagBase; }
    [[nodiscard]] bool isString() const noexcept { return tag() == kTagString; }
    [[nodiscard]] bool isSymbol() const noexcept { return tag() == kTagSymbol; }
    [[nodiscard]] bool isObject() const noexcept { return tag() == kTagObject; }
    [[nodiscard]] bool isEmpty() const noexcept { return tag() == kTagEmpty; }
    [[nodiscard]] bool isBigInt() const noexcept { return tag() == kTagBigInt; }
    [[nodiscard]] const std::u16string& bigintDigits() const noexcept { return rep()->flat(); }

    [[nodiscard]] bool asBoolean() const noexcept { return (bits_ & 1) != 0; }
    [[nodiscard]] double asNumber() const noexcept {
        double d;
        __builtin_memcpy(&d, &bits_, sizeof d);
        return d;
    }
    [[nodiscard]] const std::u16string& asString() const noexcept { return rep()->flat(); }
    // Without making a slice its own copy.
    [[nodiscard]] std::u16string_view stringView() const noexcept { return rep()->view(); }
    [[nodiscard]] size_t stringLength() const noexcept { return rep()->length(); }
    // The characters, shared (another holder of them, counted).
    [[nodiscard]] JSString stringRef() const noexcept { JSString j; j.r_ = rep(); if (j.r_) ++j.r_->refs; return j; }
    // Whether these are its characters' only holder (they may be changed in place).
    [[nodiscard]] bool stringUnshared() const noexcept { return rep() && rep()->refs == 1; }
    [[nodiscard]] bool sameString(const Value& o) const noexcept { return rep() == o.rep(); }
    [[nodiscard]] std::u16string& mutableString() noexcept { return rep()->flat(); }
    [[nodiscard]] Object* asObject() const noexcept { return reinterpret_cast<Object*>(bits_ & kPayload); }
    [[nodiscard]] Symbol* asSymbol() const noexcept { return reinterpret_cast<Symbol*>(bits_ & kPayload); }

    // For the conservative scan of machine stacks: where a boxed pointer points (or the
    // word as it is, which may be one unboxed).
    static constexpr uint64_t kPayload = (uint64_t{1} << 48) - 1;
    [[nodiscard]] static bool boxedPointer(uint64_t w) noexcept { return w >= tagged(kTagObject, 0); }

private:
    static constexpr uint64_t kTagUndefined = 0xFFF8, kTagNull = 0xFFF9, kTagBoolean = 0xFFFA, kTagEmpty = 0xFFFB, kTagObject = 0xFFFC,
                              kTagSymbol = 0xFFFD, kTagString = 0xFFFE, kTagBigInt = 0xFFFF;
    static constexpr uint64_t tagged(uint64_t tag, uint64_t payload) noexcept { return (tag << 48) | payload; }
    static constexpr uint64_t kTagBase = kTagUndefined << 48;
    static constexpr uint64_t kUndefinedBits = kTagUndefined << 48;
    static constexpr uint64_t kNullBits = kTagNull << 48;
    static constexpr uint64_t kNaNBits = 0x7FF8000000000000ull;
    static Value fromBits(uint64_t b) noexcept { Value v; v.bits_ = b; return v; }
    static uint64_t numberBits(double d) noexcept {
        uint64_t b;
        __builtin_memcpy(&b, &d, sizeof b);
        return d == d ? b : kNaNBits;
    }
    [[nodiscard]] uint64_t tag() const noexcept { return bits_ >> 48; }
    // A String or a BigInt (0xFFFE, 0xFFFF): those hold a count of their characters.
    [[nodiscard]] static bool countedBits(uint64_t b) noexcept { return (b >> 49) == (kTagString >> 1); }
    [[nodiscard]] JSString::Rep* rep() const noexcept { return reinterpret_cast<JSString::Rep*>(bits_ & kPayload); }
    [[nodiscard]] bool counted() const noexcept { return countedBits(bits_) && rep(); }
    void release() noexcept {
        if (countedBits(bits_))
            if (JSString::Rep* r = rep(); r && --r->refs == 0) delete r;
        bits_ = kUndefinedBits;
    }
    uint64_t bits_ = kUndefinedBits;
};
static_assert(sizeof(Value) == 8);

// A property's name: a string, or a symbol.
// A property's name, shared: an object's properties have the same one as the code that
// made them (a copy each was 80 bytes a property, and a heap allocation past ten letters).
class SharedName {
public:
    SharedName() = default;
    SharedName(std::u16string s) : s_(s.empty() ? JSString() : JSString::make(std::move(s))) {}
    SharedName(const char16_t* literal);
    explicit SharedName(JSString s) : s_(s && !s->empty() ? std::move(s) : JSString()) {}
    [[nodiscard]] const std::u16string& get() const noexcept {
        static const std::u16string kEmpty;
        return s_ ? *s_ : kEmpty;
    }
    operator const std::u16string&() const noexcept { return get(); }
    operator std::u16string_view() const noexcept { return get(); }
    // As a string value has it.
    [[nodiscard]] JSString str() const { return s_ ? s_ : JSString::make(); }
    [[nodiscard]] size_t size() const noexcept { return s_ ? s_->size() : 0; }
    [[nodiscard]] bool empty() const noexcept { return !s_; }
    char16_t operator[](size_t i) const noexcept { return (*s_)[i]; }
    [[nodiscard]] auto begin() const noexcept { return get().begin(); }
    [[nodiscard]] auto end() const noexcept { return get().end(); }
    bool operator==(const SharedName& o) const noexcept { return s_ == o.s_ || get() == o.get(); }
    bool operator==(const std::u16string& o) const noexcept { return get() == o; }
    bool operator==(const char16_t* o) const noexcept { return get() == o; }

private:
    JSString s_;
};

struct PropertyKey {
    SharedName name;
    Symbol* symbol = nullptr;
    // Object::keyHash's answer, worked out the first time it's asked (0: not yet). A key
    // looked up again and again (a member access's, kept on its node) isn't hashed again.
    mutable size_t hash = 0;
    PropertyKey() = default;
    PropertyKey(std::u16string n) : name(std::move(n)) {}
    PropertyKey(const char16_t* n) : name(n) {}
    explicit PropertyKey(JSString n) : name(std::move(n)) {}
    explicit PropertyKey(Symbol* s) : symbol(s) {}
    bool operator==(const PropertyKey& o) const { return symbol == o.symbol && name == o.name; }
    [[nodiscard]] bool isSymbol() const noexcept { return symbol != nullptr; }
};

// Private names (#x) are keys of their own: "\xDFFF#x\xDFFF" and which class's, made by the
// parser. A page's strings aren't like that, so nothing outside the class finds one, and
// ownKeys() doesn't list them; two classes' #x are two names.
inline constexpr char16_t kPrivateMark = 0xDFFF;
[[nodiscard]] inline bool isPrivateKey(const PropertyKey& k) noexcept {
    return !k.symbol && k.name.size() > 2 && k.name[0] == kPrivateMark && k.name[1] == u'#';
}
// As the code has it, for messages: #x.
[[nodiscard]] std::string shownKey(const PropertyKey& k);

struct PropertyKeyHash {
    size_t operator()(const PropertyKey& k) const noexcept {
        return k.symbol ? std::hash<const void*>{}(k.symbol) : std::hash<std::u16string>{}(k.name);
    }
};

enum PropertyFlags : uint8_t { kWritable = 1, kEnumerable = 2, kConfigurable = 4, kAccessor = 8 };
inline constexpr uint8_t kDefaultFlags = kWritable | kEnumerable | kConfigurable;

struct Property {
    Value value;
    Object* getter = nullptr;
    Object* setter = nullptr;
    uint8_t flags = kDefaultFlags;
};

// The keys of objects made alike (the same keys added in the same order): shared, so
// that each object holds only its values, and a place a name was found at once is where
// it is in all of them (the interpreter's caches). A tree: each shape the one before it
// with one more key. Owned by the runtime's root; never freed before it.
class Shape {
public:
    Shape() = default;
    Shape(const Shape&) = delete;
    Shape& operator=(const Shape&) = delete;
    [[nodiscard]] uint32_t count() const noexcept { return count_; }
    [[nodiscard]] const PropertyKey& keyAt(size_t i) const { build(); return *table_->keys[i]; }
    // Where a key is (-1: not here). `hash`: Object::keyHash's.
    [[nodiscard]] ptrdiff_t find(const PropertyKey& key, size_t hash) const;
    // This one with `key` added; null when there'd be too many (then the object holds
    // its own keys). `prototype`: for a prototype, which may go as many ways on from here
    // as the empty shape (see Object::withKey).
    Shape* with(const PropertyKey& key, size_t hash, bool prototype = false);
    [[nodiscard]] const Shape* parent() const noexcept { return parent_; }
    // Whether any of its keys is a symbol (the collector marks those; when none is, it
    // needn't list the keys at all).
    [[nodiscard]] bool symbolKeys() const noexcept { return symbol_keys_; }
    // Whether any may be an index (it begins with a digit): when none is, an array's end
    // or hole needn't be looked for in what the array inherits.
    [[nodiscard]] bool digitKeys() const noexcept { return digit_keys_; }
    // (A page's big prototypes and the like have hundreds: past this many keys an object
    // holds its own, and no lookup on it or through it is remembered.)
    static constexpr uint32_t kMaxKeys = 1024;
    static constexpr uint32_t kMaxFirstKeys = 8192;
    static constexpr uint32_t kMaxSecondKeys = 2048;

private:
    void build() const;
    Shape* parent_ = nullptr;
    PropertyKey key_;     // the last added
    uint32_t count_ = 0;
    bool symbol_keys_ = false, digit_keys_ = false;
    // Its keys in order, and an index of them when there are many: made when first asked.
    // Shared along a line of shapes, each one more key: each shape's are the first
    // count_, and the one at the line's end adds its own to it (an object with n keys,
    // made one by one, would otherwise leave n lists and indexes of up to n each).
    struct Table {
        std::vector<const PropertyKey*> keys;
        std::vector<uint32_t> idx;   // positions in keys (plus one; 0 is empty), by hash
        void index();
    };
    mutable std::shared_ptr<Table> table_;
    std::vector<std::pair<size_t, std::unique_ptr<Shape>>> next_;   // by the key's hash
    std::vector<uint32_t> next_idx_;   // next_ by hash (index + 1), once there are many
};

// Whatever the heap holds: objects, and symbols.
class Cell {
public:
    virtual ~Cell() = default;
    // Its size, for the collector's scan of suspended coroutines' stacks.
    [[nodiscard]] virtual size_t cellSize() const noexcept { return sizeof(Cell); }
    bool marked = false;
    // Which kind it is, for the collector (no dynamic_cast per cell).
    enum class Kind : uint8_t { Other, Object, Symbol, Env };
    Kind cell_kind = Kind::Other;
};

class Symbol : public Cell {
public:
    explicit Symbol(std::u16string d, bool has) : description(std::move(d)), has_description(has) { cell_kind = Kind::Symbol; }
    [[nodiscard]] size_t cellSize() const noexcept override { return sizeof(Symbol); }
    std::u16string description;
    bool has_description;
};

using NativeFunction = std::function<Value(Runtime&, const Value& this_value, std::span<const Value> args)>;

enum class ObjectClass : uint8_t {
    Ordinary, Array, Function, Error, Boolean, Number, String, Symbol, Arguments, Map, Set, Iterator, RegExp,
    Promise, Generator, AsyncGenerator, Internal, WeakMap, WeakSet, WeakRef, Date, ArrayBuffer, TypedArray, DataView, Proxy, BigInt,
};

// Map and Set keys: SameValueZero, hashed (strings by content, objects by identity).
struct ValueHash {
    size_t operator()(const Value& v) const noexcept;
};
struct ValueSameZero {
    bool operator()(const Value& a, const Value& b) const noexcept;
};

struct FunctionData;   // a script function's code and closure (runtime.cc)

// A built-in's C++ (most objects have none): held out of line, 8 bytes in every object
// rather than a std::function's 48. Used as one: tested, called, assigned.
class NativeSlot {
public:
    NativeSlot() = default;
    template <typename F>
    NativeSlot& operator=(F&& f) {
        fn_ = std::make_unique<NativeFunction>(std::forward<F>(f));
        return *this;
    }
    explicit operator bool() const noexcept { return fn_ && *fn_; }
    Value operator()(Runtime& rt, const Value& this_value, std::span<const Value> args) const;
    operator const NativeFunction&() const noexcept {
        static const NativeFunction none;
        return fn_ ? *fn_ : none;
    }

private:
    std::unique_ptr<NativeFunction> fn_;
};

// A map only some objects need (a Map's or Set's index): made when first written,
// read as empty till then.
template <typename M>
class LazyMap {
public:
    using iterator = typename M::iterator;
    template <typename K>
    iterator find(const K& k) { return m_ ? m_->find(k) : none().find(k); }
    iterator end() { return m_ ? m_->end() : none().end(); }
    template <typename K>
    size_t count(const K& k) const { return m_ ? m_->count(k) : 0; }
    [[nodiscard]] size_t size() const noexcept { return m_ ? m_->size() : 0; }
    void clear() { if (m_) m_->clear(); }
    template <typename... A>
    auto emplace(A&&... a) { return get().emplace(std::forward<A>(a)...); }
    auto erase(iterator it) { return get().erase(it); }
    template <typename K>
    size_t erase(const K& k) { return m_ ? m_->erase(k) : 0; }

private:
    M& get() {
        if (!m_) m_ = std::make_unique<M>();
        return *m_;
    }
    static M& none() {
        static M empty;   // (never written: only found in)
        return empty;
    }
    std::unique_ptr<M> m_;
};

// An ArrayBuffer's bytes, shared by the views on it.
struct BufferData {
    std::vector<uint8_t> bytes;
    bool detached = false;
    bool resizable = false;
    size_t max_length = 0;
};

class Object : public Cell {
public:
    explicit Object(Object* proto, ObjectClass cls = ObjectClass::Ordinary) : cls(cls), prototype(proto) { cell_kind = Kind::Object; }
    ~Object() override;
    [[nodiscard]] size_t cellSize() const noexcept override { return sizeof(Object); }

    // The small ones together, first, in the cell's own six spare bytes: among the rest
    // each was padded out to eight. (The machine code reads cls, extensible and html_dda,
    // so those are whole bytes; the rest are bits.)
    ObjectClass cls;
    bool extensible = true;
    // [[IsHTMLDDA]] (document.all): false as a boolean, typeof "undefined", == null.
    bool html_dda = false;
    // A built-in that keeps nothing in its own heap buffers while it calls back into
    // JavaScript (or roots what it keeps): a collection may run inside it.
    bool gc_safe : 1 = false;
    bool constructor : 1 = false;         // can be called with new
    bool class_constructor : 1 = false;   // can only be called with new
    bool length_readonly : 1 = false;     // an array whose length was made non-writable
    bool derived : 1 = false;             // a class that extends another
    // A promise's state (pending, fulfilled, rejected), and whether it's been handled.
    bool promise_handled : 1 = false;
    uint8_t promise_state : 2 = 0;
    uint8_t iter_kind = 0;            // an iterator's
    uint8_t host_kind = 0;            // the embedder's: which kind of thing `host` is
    Object* prototype;

    // Own properties, in the order they were made.
    [[nodiscard]] Property* own(const PropertyKey& key);
    [[nodiscard]] const Property* own(const PropertyKey& key) const;
    // With the key's hash (keyHash) already worked out: a name looked up over and over.
    [[nodiscard]] const Property* ownHashed(const PropertyKey& key, size_t hash) const;
    // Where an own property is in the order they were made (-1: none), and the one there
    // if it's still that name's (a lookup's cached place, checked).
    [[nodiscard]] ptrdiff_t ownPos(const PropertyKey& key, size_t hash) const noexcept { return find(key, hash, true); }
    [[nodiscard]] Property* ownAt(size_t pos, const PropertyKey& key, size_t hash) noexcept;
    Property& define(const PropertyKey& key, Property p);
    // A property it surely hasn't yet (a new object's), added without looking for it first.
    Property& defineNew(const PropertyKey& key, Property p);
    // A script function's own (length, name, prototype...) are made when one's asked for, or
    // another's added, or they're listed: most functions are only called.
    void ownPropertiesLater(Runtime& rt) noexcept { later_ = &rt; }
    // Room for so many properties, made before they're added (one allocation, not several).
    void reserveProps(size_t n) {
        if (shape_) values_.reserve(n);
        else dict().props.reserve(n);
    }
    // Each own property, in order (no copy of the keys made, as ownKeys does).
    template <typename F>
    void forEachOwn(F&& f) const {
        if (shape_) {
            for (size_t i = 0; i < values_.size(); ++i) f(shape_->keyAt(i), values_[i]);
        } else {
            if (rare_ && rare_->dict)
                for (const auto& [k, p] : rare_->dict->props)
                    if (p.flags != kTombstone) f(k, p);
        }
    }
    // Its own properties are all of them plain values under names that aren't indexes, in
    // the order forEachOwn has them: listed and copied with nothing called.
    [[nodiscard]] bool plainOwn() const noexcept {
        if (cls != ObjectClass::Ordinary || !shape_ || later_ || !elements.empty() || shape_->digitKeys() || shape_->symbolKeys()) return false;
        for (const Property& p : values_)
            if (p.flags & kAccessor) return false;
        return true;
    }
    // `{...from}`: the enumerable ones of an object that's plainOwn. At once into an empty
    // one, whose shape is then the same (React's props are copied at every redrawing).
    void copyPlain(const Object& from) {
        const bool all = shape_ && !later_ && values_.empty() && shape_->count() == 0 &&
                         std::all_of(from.values_.begin(), from.values_.end(), [](const Property& p) { return p.flags == kDefaultFlags; });
        values_.reserve(std::max(values_.capacity(), values_.size() + from.values_.size()));
        if (all) {
            shape_ = from.shape_;
            values_.assign(from.values_.begin(), from.values_.end());
            return;
        }
        for (size_t i = 0; i < from.values_.size(); ++i)
            if (from.values_[i].flags & kEnumerable) define(from.shape_->keyAt(i), {from.values_[i].value});
    }
    // A key's hash, worked out once and kept in it.
    [[nodiscard]] static size_t keyHash(const PropertyKey& k) noexcept;
    // Its shape (null: it holds its own keys, past many of them, or after a delete).
    [[nodiscard]] const Shape* shape() const noexcept { return shape_; }
    [[nodiscard]] Property& slot(size_t i) noexcept { return values_[i]; }
    void setShape(Shape* s) noexcept { shape_ = s; }
    // Shape s's own one more key (its next from this object's): its value added there.
    void addShaped(Shape* s, Property p) {
        shape_ = s;
        values_.push_back(std::move(p));
    }
    [[nodiscard]] size_t shapedCount() const noexcept { return values_.size(); }
    // Some of its own not made yet (a script function's length, name...).
    [[nodiscard]] bool ownLater() const noexcept { return later_ != nullptr; }
    // A key that's among those (it has none else of its own till they're made).
    [[nodiscard]] static bool isFunctionsOwn(const PropertyKey& key) noexcept;
    bool remove(const PropertyKey& key);
    [[nodiscard]] std::vector<PropertyKey> ownKeys() const;   // indexes, strings, then symbols, as the spec orders them

    // An array's elements, kept apart for speed; holes are Value::empty().
    std::vector<Value> elements;

    // Functions.
    NativeSlot native;
    std::shared_ptr<FunctionData> code;
    // A bound function's target, this and leading arguments (in its rare part, below).
    struct BoundData {
        Object* target = nullptr;
        Value this_value;
        std::vector<Value> args;
    };

    // Boolean, Number, String and Symbol wrappers' value; an iterator's state.
    Value primitive;
    size_t cursor = 0;
    Object* target = nullptr;   // an iterator's subject
    // (iter_kind, html_dda: with the other small ones, above.)
    // Internal slots: a built-in closure's captured values, a promise's reactions.
    std::vector<Value> slots;
    // (A promise's state: above; its result is `primitive`.)

    // What only Maps, Sets, RegExps, ArrayBuffers, their views, bound functions, objects
    // without a shape and a few built-ins have: out of line, made when first asked for.
    // (Every object carried these: an object was 312 bytes, five cache lines, each read
    // for every live object a collection marks; now 192, three.)
private:
    struct Dict;

public:
    struct Rare {
        std::vector<std::pair<Value, Value>> entries;   // Map and Set, in insertion order (deleted ones empty)
        LazyMap<std::unordered_map<Value, size_t, ValueHash, ValueSameZero>> index;   // a key's place in entries
        // A RegExp's compiled pattern; its source is `primitive`.
        std::shared_ptr<const regex::Program> regexp;
        // An ArrayBuffer's bytes; a typed array's or DataView's window on its buffer
        // (`target`): its kind, where it starts, and its length (elements, or bytes for a
        // DataView), or all the rest of a resizable buffer when it tracks it.
        std::shared_ptr<BufferData> buffer;
        size_t view_offset = 0;
        size_t view_length = 0;
        uint8_t view_kind = 0;
        bool view_tracking = false;
        uint8_t reshaped = 0;   // deletes it kept a shape through (see Object::remove)
        // A built-in's own C++ state, kept as long as the object is (a WebAssembly.Module's).
        std::shared_ptr<void> native_state;
        std::unique_ptr<BoundData> bound;   // set: it's a bound function
        std::unique_ptr<Dict> dict;         // its own properties, without a shape (see Dict)
    };
    // Its rare part, made if it hasn't one yet; or null if it hasn't (nothing made).
    Rare& rare() const {
        if (!rare_) rare_ = std::make_unique<Rare>();
        return *rare_;
    }
    [[nodiscard]] Rare* rareIf() const noexcept { return rare_.get(); }
    // A bound function's (null: it isn't one).
    [[nodiscard]] BoundData* bound() const noexcept { return rare_ ? rare_->bound.get() : nullptr; }

    // A generator's or async function's suspended body.
    std::shared_ptr<Coroutine> co;

    // The embedder's: what a DOM wrapper stands for, and which kind of thing it is.
    void* host = nullptr;   // (and host_kind, above)

private:
    friend struct ObjectLayout;   // where the JIT's machine code finds these (vm.cc)
    mutable std::unique_ptr<Rare> rare_;
    // With a shape: its values, in the shape's order.
    Shape* shape_ = nullptr;
    std::vector<Property> values_;
    void ownKeysNow();   // from the shape into props_ (and no shape from then on)
    Shape* withKey(const PropertyKey& key, size_t hash) const;   // its shape with key added (see Shape::with)
    [[nodiscard]] bool prototypeLike() const;   // it has its own constructor
    // Without one: in the order they were made. A removed one stays as a tombstone (flags
    // kTombstone) until enough have piled up to compact, so a delete is O(1).
    // (Most objects have a shape: the rest's, out of line, in the rare part.)
    struct Dict {
        std::vector<std::pair<PropertyKey, Property>> props;
        // Positions in props (plus one; 0 is empty), by key hash with linear probing.
        // Only once there are enough properties for a scan to be slow.
        std::vector<uint32_t> index;
        uint32_t dead = 0;
    };
    Dict& dict() const {
        Rare& r = rare();
        if (!r.dict) r.dict = std::make_unique<Dict>();
        return *r.dict;
    }
    Runtime* later_ = nullptr;
    void makeOwn() const;   // those put off
    static constexpr uint8_t kTombstone = 0xFF;
    static constexpr size_t kScanMax = 8;
    static constexpr uint32_t kReshapeKeys = 256;   // (see remove)
    static constexpr uint8_t kReshapes = 4, kPrototypeReshapes = 255;
    [[nodiscard]] ptrdiff_t find(const PropertyKey& key) const noexcept { return find(key, 0, false); }
    [[nodiscard]] ptrdiff_t find(const PropertyKey& key, size_t hash, bool hashed) const noexcept;
    void place(uint32_t pos) noexcept;
    void reindex();
};

// A thrown JavaScript value, as it travels through the C++ that runs it.
struct Thrown {
    Value value;
};

// The page ran too long, or out of memory or stack: stops everything, catch or not.
struct Terminated {
    std::string why;
};

std::u16string utf16(std::string_view utf8);
std::string utf8(std::u16string_view utf16);

// A job for the microtask queue: a promise reaction, a thenable to follow, or a callback.
struct Job {
    uint8_t kind = 0;
    Value a, b, c;
};

// A page's import maps (<script type="importmap">): bare names like "react", and
// URL prefixes, mapped to where they really are; scoped by the importing module's URL.
class ImportMap {
public:
    // Adds a map's JSON, its relative addresses read against `base`. False if it isn't a map.
    bool add(std::string_view json, const std::string& base);
    // A specifier resolved for a module at `referrer`: through the map, else as a URL
    // ("./a.js", "/a.js", "https://…"). Empty if it can't be (a bare name nobody mapped).
    [[nodiscard]] std::string resolve(const std::string& specifier, const std::string& referrer) const;
    [[nodiscard]] bool empty() const noexcept { return imports_.empty() && scopes_.empty(); }

private:
    using Entries = std::vector<std::pair<std::string, std::string>>;   // longest key first
    Entries imports_;
    std::vector<std::pair<std::string, Entries>> scopes_;              // longest prefix first
};

// The specifiers a module's import and export-from declarations name, in order, or
// nothing if it doesn't parse as a module. For loaders that fetch a graph ahead.
std::vector<std::string> moduleRequests(std::string_view source);

// A script or module parsed before it's run, on any thread: running that very source
// takes the parse instead of making its own (moduleRequests looks at it too). What's never
// run is let go as others come, or by forgetParsed.
void parseAhead(const std::string& source, bool module);
void forgetParsed();

// What a module loader gives the runtime: the source at a URL, or an error.
struct ModuleSource {
    bool ok = false;
    std::string source;
    std::string error;
};

class Runtime {
public:
    Runtime();
    ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    struct Result {
        bool ok = false;
        Value value;          // the last statement's, as eval would give
        std::string error;    // for a failure: what was thrown, as text
        std::string where;    // and where, " (url:line)", if it was an error that knows
        Value thrown;         // and itself (kept by nobody: to be used at once, or put where it is)
    };
    // Runs a script in the global scope. `want_value`: whether its completion value is
    // wanted (the result's value); a page's scripts don't need one, and keeping each
    // statement's held on to strings a script then couldn't grow in place.
    Result evaluate(std::string_view source, std::string_view name = "script", bool want_value = true);
    // The same, with `scope` as the script's own global: its names are looked up there
    // first (then in the global object), and its var and function declarations are made
    // there (a blank frame's script, its window an object over this one's global).
    Result evaluateIn(std::string_view source, std::string_view name, Object* scope, bool want_value = false);
    // Whether statements' completion values are kept: while running code whose value
    // someone wants (eval, a script asked for its result).
    bool want_completion = true;

private:
    Result evaluateScript(std::string_view source, std::string_view name, bool want_value, Object* scope);

public:

    // Modules. The loader fetches a module's source by its absolute URL and calls
    // `done` with it, now or later (from the embedder's event loop). Without one,
    // imports fail.
    using ModuleLoader = std::function<void(const std::string& url, std::function<void(ModuleSource)> done)>;
    void setModuleLoader(ModuleLoader loader) { module_loader_ = std::move(loader); }
    // Runs a module (and what it imports) whose own URL is `url`. It finishes when its
    // imports have loaded and any top-level await is done; `done` hears how it went.
    void evaluateModule(std::string_view source, const std::string& url, std::function<void(Result)> done = {});
    // How a specifier resolves against a referrer's URL ("./a.js", "/x.js", "https://...").
    static std::string resolveSpecifier(const std::string& specifier, const std::string& referrer);
    // What a classic script's import() resolves against when its own name isn't a URL.
    std::string base_url;
    // The page's import maps; every module specifier goes through them.
    ImportMap import_map;
    // The engine's own (modules.cc).
    struct Modules;
    struct ModulesDeleter { void operator()(Modules* m) const; };
    Modules& modulesForLoader();
    [[nodiscard]] const ModuleLoader& moduleLoader() const noexcept { return module_loader_; }
    [[nodiscard]] Env* globalEnv() const noexcept { return global_env_; }

    // Promises and the microtask queue.
    Object* newPromise();
    // As the promise's resolve function would: a thenable is followed, anything else fulfils.
    void resolvePromise(Object* promise, const Value& resolution);
    void rejectPromise(Object* promise, const Value& reason);
    void enqueueJob(Job job) { jobs_.push_back(std::move(job)); }
    void enqueueMicrotask(const Value& fn) { jobs_.push_back(Job{2, fn, {}, {}}); }
    // Runs queued jobs until there are none; an uncaught error in one is reported to the
    // console and the rest still run. Rejections nobody handled are reported after.
    void runJobs();
    [[nodiscard]] bool hasPendingJobs() const noexcept { return !jobs_.empty(); }

    // console.log and friends: level is "log", "warn", "error" and so on.
    void setConsole(std::function<void(std::string_view level, const std::string& text)> sink) { console_ = std::move(sink); }
    // Where errors nothing caught go when no script is on the stack to throw to: a
    // failing microtask, a promise rejected with no handler. The console by default.
    void setErrorReporter(std::function<void(const std::string& message)> sink) { error_reporter_ = std::move(sink); }
    // A promise rejected with nobody handling it, first offered here (a page's
    // "unhandledrejection"); true: it was dealt with, nothing to report.
    std::function<bool(const Value& promise, const Value& reason)> unhandled_rejection;
    std::function<void(const Value& thrown)> uncaught_error;   // a job let one out (else the error reporter has its text)
    void reportError(const std::string& message) {
        if (error_reporter_) error_reporter_(message);
        else emitConsole("error", message);
    }
    // How much work one evaluate() may do before it's stopped.
    void setStepBudget(uint64_t steps) { step_budget_ = steps; }
    // Called now and then as a script runs, for whoever's kept waiting by it. It mustn't
    // run any, nor touch the page.
    std::function<void()> on_breathe;
    // And in a collection that holds the page up. Nothing of this runtime may be touched in
    // it, let alone run: an event told to a script makes an object.
    std::function<void()> on_collecting;
    // A new task (an event, a timer) starts with the whole budget again.
    void resetSteps() { steps_ = 0; }
    // For machine code that counts steps itself (js/jit.h).
    uint64_t* stepCounter() noexcept { return &steps_; }
    const uint64_t* stepBudget() const noexcept { return &step_budget_; }

    [[nodiscard]] Object* global() const noexcept { return global_; }

    // For bindings: objects, functions and properties made from C++.
    Object* newObject(Object* proto = nullptr);
    Object* newArray(std::vector<Value> elements = {});
    Object* newFunction(std::u16string name, int length, NativeFunction fn, bool constructor = false);
    Object* newError(const char* kind, const std::string& message);
    Symbol* newSymbol(std::u16string description, bool has_description = true);
    // A RegExp, as /source/flags would make it; a bad pattern throws a SyntaxError.
    Object* newRegExp(const std::u16string& source, const std::u16string& flags);
    // Detaches an ArrayBuffer (its bytes go; views on it read as empty). False if it isn't one.
    bool detachArrayBuffer(const Value& buffer);
    // An ArrayBuffer holding these bytes; and the bytes an ArrayBuffer or a view on one holds.
    Object* newArrayBuffer(std::string_view bytes);
    bool bufferBytes(const Value& source, std::string& out);
    // The same bytes in place (writable, valid until the script runs again): false, and
    // nothing, if it isn't one of those or its window is out of its buffer's bounds.
    bool bufferSpan(const Value& source, std::span<uint8_t>& out);
    // IsRegExp: an object with a truthy Symbol.match, or else a RegExp.
    bool isRegExp(const Value& v);
    void put(Object* o, const PropertyKey& key, Value v, uint8_t flags = kWritable | kConfigurable);
    void method(Object* o, const char16_t* name, int length, NativeFunction fn);

    // The language's operations, for bindings and the built-ins.
    Value get(const Value& base, const PropertyKey& key);
    Value get(Object* o, const PropertyKey& key, const Value& receiver);
    void set(const Value& base, const PropertyKey& key, const Value& v, bool strict = true);
    bool set(Object* o, const PropertyKey& key, const Value& v, const Value& receiver);
    bool has(Object* o, const PropertyKey& key);
    bool deleteProperty(Object* o, const PropertyKey& key);
    // The rest of an object's internal methods, a proxy's going through its handler.
    bool getOwnProperty(Object* o, const PropertyKey& key, Property& out);
    std::vector<PropertyKey> ownPropertyKeys(Object* o);
    // From a descriptor object; false (or a TypeError, when `throws`) if it can't be done.
    bool defineOwnProperty(Object* o, const PropertyKey& key, const Value& descriptor, bool throws = true);
    Object* getPrototypeOf(Object* o);
    bool setPrototypeOf(Object* o, Object* proto);
    bool isExtensible(Object* o);
    bool preventExtensions(Object* o);
    // IsArray: an Array, or a proxy for one.
    bool isArray(const Value& v);
    Value call(const Value& fn, const Value& this_value, std::span<const Value> args);
    Value construct(const Value& fn, std::span<const Value> args, Object* new_target = nullptr);
    [[nodiscard]] bool isCallable(const Value& v) const;
    [[nodiscard]] bool isConstructor(const Value& v) const;

    [[nodiscard]] bool toBoolean(const Value& v) const;
    double toNumber(const Value& v);
    double toIntegerOrInfinity(const Value& v);
    int32_t toInt32(const Value& v);
    uint32_t toUint32(const Value& v);
    JSString toString(const Value& v);
    std::u16string toStringValue(const Value& v) { return *toString(v); }
    Object* toObject(const Value& v);
    Value toPrimitive(const Value& v, const char* hint = "default");
    PropertyKey toPropertyKey(const Value& v);
    uint64_t lengthOf(Object* o);
    [[nodiscard]] static bool strictEquals(const Value& a, const Value& b);
    bool looseEquals(const Value& a, const Value& b);
    [[nodiscard]] static bool sameValue(const Value& a, const Value& b);
    [[nodiscard]] static bool sameValueZero(const Value& a, const Value& b);
    static std::u16string numberToString(double d, int radix = 10);
    static double stringToNumber(std::u16string_view s);
    Value typeOf(const Value& v);

    // Throws a new error of this kind ("TypeError", "RangeError"...), as the script would.
    [[noreturn]] void throwError(const char* kind, const std::string& message);

    // Iteration, through Symbol.iterator.
    std::vector<Value> iterateToList(const Value& iterable);
    // One value at a time, as the spec's loops over an iterator go: an endless iterator
    // is fine as long as `each` stops it by throwing, and the iterator is closed (its
    // return()) when `each` throws, the original exception winning.
    void iterate(const Value& iterable, const std::function<void(const Value&)>& each);
    Object* createIterResult(const Value& value, bool done);

    // Well-known objects and symbols.
    Object* object_prototype = nullptr;
    Object* function_prototype = nullptr;
    Object* array_prototype = nullptr;
    // An embedder's lists (NodeList, NamedNodeMap): arrays inside, but not to a page. What
    // has one of these for its prototype is no array to Array.isArray, JSON or concat.
    Object* list_prototypes[2] = {};
    [[nodiscard]] bool isListPrototype(const Object* o) const noexcept { return o && (o == list_prototypes[0] || o == list_prototypes[1]); }
    // The next up the chain, as instanceof sees it: a list isn't an Array there either.
    Object* aboveForInstance(Object* o) { return isListPrototype(o) ? object_prototype : getPrototypeOf(o); }
    Object* array_constructor = nullptr;      // the intrinsic Array, and its [Symbol.species] getter:
    Object* array_species_getter = nullptr;   // a plain array's species, quickly
    Object* string_prototype = nullptr;
    Object* number_prototype = nullptr;
    Object* boolean_prototype = nullptr;
    Object* symbol_prototype = nullptr;
    Object* error_prototype = nullptr;
    Object* iterator_prototype = nullptr;
    Object* array_iterator_prototype = nullptr;
    Object* map_prototype = nullptr;
    Object* set_prototype = nullptr;
    Object* regexp_prototype = nullptr;
    Object* regexp_string_iterator_prototype = nullptr;
    Object* regexp_exec = nullptr;   // RegExp.prototype.exec, for the fast path
    Object* regexp_constructor = nullptr;
    Object* promise_prototype = nullptr;
    Object* bigint_prototype = nullptr;
    Object* promise_constructor = nullptr;
    Object* promise_then = nullptr;   // Promise.prototype.then, as installed
    Object* generator_prototype = nullptr;              // %GeneratorPrototype%
    Object* async_generator_prototype = nullptr;        // %AsyncGeneratorPrototype%
    Object* async_iterator_prototype = nullptr;
    Object* generator_function_prototype = nullptr;
    Object* async_function_prototype = nullptr;
    Object* async_generator_function_prototype = nullptr;
    Object* async_from_sync_iterator_prototype = nullptr;
    Object* array_buffer_prototype = nullptr;
    Object* typed_array_prototype = nullptr;     // %TypedArray%.prototype
    Object* typed_array_constructors[11] = {};   // Int8Array … Float64Array, BigInt64Array, BigUint64Array
    Object* data_view_prototype = nullptr;
    Object* eval_function = nullptr;   // the global eval, which a direct call recognizes
    std::unordered_map<std::string, Object*> error_prototypes;
    Symbol* sym_iterator = nullptr;
    Symbol* sym_to_primitive = nullptr;
    Symbol* sym_to_string_tag = nullptr;
    Symbol* sym_has_instance = nullptr;
    Symbol* sym_match = nullptr;
    Symbol* sym_match_all = nullptr;
    Symbol* sym_replace = nullptr;
    Symbol* sym_search = nullptr;
    Symbol* sym_split = nullptr;
    Symbol* sym_species = nullptr;
    Symbol* sym_is_concat_spreadable = nullptr;
    Symbol* sym_async_iterator = nullptr;
    Symbol* sym_unscopables = nullptr;
    std::unordered_map<std::u16string, Symbol*> symbol_registry;

    // Heap.
    template <typename T, typename... A>
    T* allocate(A&&... args) {
        if (++allocations_ > kMaxCells) throw Terminated{"out of memory"};
        auto* c = new T(std::forward<A>(args)...);
        if constexpr (std::is_same_v<T, Object>)
            if (c->cls != ObjectClass::Proxy) c->setShape(&root_shape_);
        cells_.push_back(c);
        if ((allocations_ & 1023) == 0 && !dead_.empty()) [[unlikely]] freeDead(4096);
        return c;
    }
    // The last collection's dead cells, freed some at a time: as new ones are made, and by
    // the embedder between tasks. (All at once, they were a third of a collection's pause.)
    // How many are left.
    size_t freeDead(size_t most);
    // An object made with a coroutine: the collector unwinds those nothing reaches.
    void noteCoroutine(Object* holder) { co_holders_.push_back(holder); }
    // Frees what nothing reachable refers to. Between scripts, or at a safe point while
    // one runs (safePoint): then the running stacks are scanned for cells
    // (conservatively), along with each call's function, this and arguments, the
    // interpreter's heap buffers (TempRoots) and the embedder's (host_roots).
    // What's found dead is freed before it returns, or (`now` false) left to freeDead.
    void collectGarbage(bool now = true);
    [[nodiscard]] size_t heapSize() const noexcept { return cells_.size(); }
    // The heap's size after the last collection, whatever ran it (mid-script or between
    // tasks): what the embedder's own collections measure growth from.
    [[nodiscard]] size_t liveAfterGc() const noexcept { return live_after_gc_; }
    // The heap size the first collection waits for. A page's start makes some 600,000 cells
    // (daum.net) and would stop for 85 ms in the middle of it: the embedder's own, once the
    // page is quiet, comes soon after. (XWEB_GC_FIRST=n: another, for comparing.)
    [[nodiscard]] static size_t firstGc();
    // Called by the interpreter where a collection may run mid-script (a loop's next
    // round, a call's start): it does once the heap has grown enough, unless C++ that
    // holds values where the collector can't see them is on the stack (NoGc).
    void safePoint() {
        if ((cells_.size() >= gc_next_ || external_since_gc_ >= kExternalGrowth) && gc_inhibit == 0) collectMidScript();
    }
    // Somebody waits for what the page does next (a click): the next collection that would
    // stop a script comes half as late again, if the page's rest hasn't run one by then.
    // (youtube.com's way home from a video stopped for 165 ms just before the page came.)
    // Once for each collection, however many clicks.
    void putOffGc() noexcept { gc_next_ = std::max(gc_next_, gc_due_ + gc_due_ / 2); }
    // Bytes held off the heap for a cell (an ArrayBuffer's), which the cell count doesn't
    // show: so many since the last collection start one too. (A video player's segments,
    // a few MB an ArrayBuffer, had piled up to a GB before the cells had doubled.)
    void noteExternal(size_t bytes) noexcept { external_since_gc_ += bytes; }
    static constexpr size_t kExternalGrowth = 64u << 20;
    [[nodiscard]] size_t externalSinceGc() const noexcept { return external_since_gc_; }
    // While one lives, no collection runs mid-script: a built-in that keeps values in
    // its own heap buffers while calling back into JavaScript holds one.
    struct NoGc {
        Runtime& rt;
        explicit NoGc(Runtime& r) : rt(r) { ++rt.gc_inhibit; }
        ~NoGc() { --rt.gc_inhibit; }
        NoGc(const NoGc&) = delete;
        NoGc& operator=(const NoGc&) = delete;
    };
    size_t gc_inhibit = 0;
    // The embedder's values (wrappers, timers, pending callbacks), for every collection.
    std::function<void(std::vector<Value>&)> host_roots;
    // In a collection between scripts, once everything's marked: what else is to be kept for
    // what is by now (asked again till it's nothing more), then a last look before the rest
    // goes, to forget what isn't marked. (Not mid-script: C++ may hold what no root shows.)
    std::function<void(std::vector<Value>&)> host_ties;
    std::function<void()> host_sweep;
    bool collecting_mid_script = false;   // for host_roots: whether those two are left out
    // How many collections ran mid-script (for tests), and the smallest heap growth that
    // starts one (lowered by XWEB_GC_STRESS to collect at nearly every safe point).
    size_t mid_script_collections = 0;
    size_t gc_min_growth = 500'000;
    void setGcGrowth(size_t cells) {
        gc_min_growth = cells ? cells : 1;
        gc_next_ = gc_due_ = cells_.size() + gc_min_growth;
    }
    // What each call in progress was given: kept alive while it runs, whoever holds it.
    struct CallRoots {
        const Value* fn;
        const Value* self;
        const Value* args;
        size_t count;
    };
    std::vector<CallRoots> call_roots;
    // Scopes a call keeps off the collected heap (they die with it): roots while it runs.
    // Calls nest, so their owned scopes are one stack: each call's on top of its caller's.
    std::vector<Env*> owned_stack;
    // Owned scopes done with, kept to be made again: a call made two or three heap
    // allocations for its scope alone, freed as it returned.
    std::vector<Env*> env_pool;

    // The interpreter's own (runtime.cc).
    void step() {
        if ((++steps_ & 0x3FFF) == 0 || steps_ > step_budget_) stepSlow();
    }
    void stepSlow();
    // Many steps at once (the regex matcher, which counts its own).
    void steps(uint64_t n) {
        steps_ += n;
        if (steps_ > step_budget_) throw Terminated{"the script ran too long"};
    }
    std::vector<Env*> env_stack;
    // The coroutine running now (a generator's or async function's body), if any.
    Coroutine* current_co = nullptr;
    // Heap buffers of values the interpreter is using (TempRoots), for the collector.
    std::vector<std::vector<Value>*> temp_lists;
    // Promises rejected with no handler yet, reported after the jobs run.
    std::vector<Object*> pending_rejections;
    // A tagged template's strings array, made once per call site: lit and friends
    // recognise a template by that identity, and remake the DOM when it changes.
    std::unordered_map<const void*, Object*> template_objects;
    // Changes whenever a name may newly stand between code and a global it found before:
    // a script's top-level let/const/class, a direct eval's var. (The VM's global name
    // caches hold while it doesn't.)
    uint64_t scope_gen = 1;
    // typeof's answers, made once each (minified code asks by the million).
    Value typeof_names[8];
    // Changes whenever a variable found in a closure's scopes might not be where it was: a
    // collection (its scope may be gone), or a direct eval's names before it.
    uint64_t place_gen = 1;
    size_t call_depth = 0;
    size_t eval_depth = 0;   // C++ recursion in the interpreter
    std::vector<Value> extra_roots;   // values bindings keep while a script runs
    Object* construct_target = nullptr;   // while a built-in constructor runs under new
    Object* array_values_ = nullptr;      // Array.prototype.values, for the fast path
    // %TypedArray%.prototype.length's getter: the VM gives a typed array's length itself.
    Object* typed_array_length_getter = nullptr;
    Object* string_char_code_at = nullptr;   // String.prototype.charCodeAt, as made (the VM's fast path)
    // The strings of one code unit below 256, made once: what s[i] gives (a new string each
    // time was most of a tokenizer's loop).
    Value one_char_strings[256];
    // The last successful match, for the legacy RegExp.$1 and friends.
    JSString regexp_last_input;   // shared, not copied: a match against a long string was O(its length)
    std::vector<int> regexp_last_caps;
    // Compiled patterns by flags and source: a loop's literal compiles once.
    std::unordered_map<std::u16string, std::shared_ptr<const regex::Program>> regexp_cache;
    void emitConsole(std::string_view level, const std::string& text) {
        if (console_) console_(level, text);
    }

    static constexpr size_t kMaxCallDepth = 10'000;   // the stack itself is checked too
    static constexpr size_t kMaxCells = 20'000'000;

private:
    void installBuiltins();
    void installRegExp();
    void installPromise();
    void installDate();
    void installTypedArrays();
    void installProxyAndReflect();
    void installBigInt();
    void installGenerators();
    void installWebAssembly();
    void markModules(std::vector<Cell*>& todo);
    std::deque<Job> jobs_;
    ModuleLoader module_loader_;
    std::unique_ptr<Modules, ModulesDeleter> modules_;
    std::vector<Cell*> cells_;
    std::vector<Cell*> dead_;            // off cells_, found dead, not freed yet (freeDead)
    std::vector<Object*> co_holders_;    // each live object with a coroutine (noteCoroutine)
    size_t cells_sorted_ = 0;   // so many of cells_, from the start, by address
    size_t allocations_ = 0;
    size_t live_after_gc_ = 0;
    size_t gc_next_ = firstGc();   // the heap size at which a safe point collects
    size_t gc_due_ = gc_next_;     // as the last collection set it (see putOffGc)
    size_t external_since_gc_ = 0;
    void collectMidScript();
    void collect(bool mid_script, bool breathes);
    std::vector<std::shared_ptr<struct Program>> programs_;   // every script's tree, kept for its functions
    std::unordered_map<std::u16string, std::shared_ptr<struct Program>> eval_cache_;   // eval'd source, parsed once
    friend Value evalCode(Runtime& rt, const std::u16string& source, Env* env, bool strict, bool direct);
    Object* global_ = nullptr;
    Env* global_env_ = nullptr;
    std::function<void(std::string_view, const std::string&)> console_;
    std::function<void(const std::string&)> error_reporter_;
    uint64_t step_budget_ = 200'000'000;
    Shape root_shape_;   // (before anything with a shape goes; see allocate)
    uint64_t steps_ = 0;
    friend class Interpreter;
    friend struct Builtins;
};

// What was thrown, as a line of text: "TypeError: x is not a function".
std::string describe(Runtime& rt, const Value& thrown);
// What was thrown, for a line after "Uncaught ": an error's name and message, an
// object's message or a glimpse of its properties, a value as a string.
std::string describeValue(Runtime& rt, const Value& thrown);
// Where an error was made, " (url:line)" from its stack, or "".
std::string describeWhere(Runtime& rt, const Value& thrown);

}  // namespace fbx::xweb::js
