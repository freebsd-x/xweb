#include "wasm.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace fbx::xweb::js::wasm {

namespace {

struct DecodeError {
    std::string why;
};

// The module's bytes, read in order.
struct Reader {
    const uint8_t* p;
    size_t at, end;
    Reader(const std::string& s, size_t from, size_t to) : p(reinterpret_cast<const uint8_t*>(s.data())), at(from), end(to) {}
    [[noreturn]] static void fail(const std::string& why) { throw DecodeError{why}; }
    bool done() const { return at >= end; }
    uint8_t byte() {
        if (at >= end) fail("unexpected end");
        return p[at++];
    }
    uint64_t uleb(int bits = 32) {
        uint64_t r = 0;
        const int max_bytes = (bits + 6) / 7;
        for (int i = 0;; ++i) {
            if (i >= max_bytes) fail("integer representation too long");
            const uint8_t b = byte();
            r |= static_cast<uint64_t>(b & 0x7f) << (7 * i);
            if (!(b & 0x80)) {
                if (i == max_bytes - 1 && bits % 7 && (b & 0x7f) >> (bits % 7)) fail("integer too large");
                break;
            }
        }
        return r;
    }
    uint32_t u32() { return static_cast<uint32_t>(uleb(32)); }
    int64_t sleb(int bits) {
        int64_t r = 0;
        int shift = 0;
        uint8_t b;
        do {
            b = byte();
            if (shift >= bits + 7) fail("integer representation too long");
            r |= static_cast<int64_t>(b & 0x7f) << shift;
            shift += 7;
        } while (b & 0x80);
        if (shift < 64 && (b & 0x40)) r |= -(static_cast<int64_t>(1) << shift);
        return r;
    }
    std::string name() {
        const uint32_t n = u32();
        if (n > end - at) fail("unexpected end");
        std::string s(reinterpret_cast<const char*>(p + at), n);
        at += n;
        return s;
    }
    uint8_t valType() {
        const uint8_t t = byte();
        if (t != I32 && t != I64 && t != F32 && t != F64 && t != FuncRef && t != ExternRef) fail(t == V128 ? "SIMD isn't supported" : "invalid value type");
        return t;
    }
    Limits limits(bool memory) {
        const uint8_t flags = byte();
        if (flags > (memory ? 7 : 5)) fail("invalid limits flags");
        if (flags & 2) fail("shared memory isn't supported");
        const bool is64 = flags & 4;
        Limits l;
        l.min = is64 ? uleb(64) : u32();
        if (flags & 1) l.max = is64 ? uleb(64) : u32();
        return l;
    }
    ConstExpr constExpr() {
        const size_t from = at;
        for (;;) {
            const uint8_t op = byte();
            if (op == 0x0b) break;
            switch (op) {
                case 0x41: sleb(32); break;
                case 0x42: sleb(64); break;
                case 0x43: at += 4; break;
                case 0x44: at += 8; break;
                case 0x23: case 0xd2: u32(); break;
                case 0xd0: byte(); break;
                case 0x6a: case 0x6b: case 0x6c: case 0x7c: case 0x7d: case 0x7e: break;   // extended constants
                default: fail("constant expression required");
            }
            if (at > end) fail("unexpected end");
        }
        return ConstExpr(p + from, p + at);
    }
};

// Skips an instruction's immediates (its opcode read); false for one we don't run.
void skipImmediates(Reader& r, uint32_t op) {
    switch (op) {
        case 0x02: case 0x03: case 0x04: {
            const uint8_t b = r.p[r.at];
            if (b == 0x40 || b == I32 || b == I64 || b == F32 || b == F64 || b == FuncRef || b == ExternRef) r.at++;
            else if (b == V128) Reader::fail("SIMD isn't supported");
            else r.sleb(33);
            break;
        }
        case 0x0c: case 0x0d: case 0x10: case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25: case 0x26: case 0xd2: r.u32(); break;
        case 0x0e: {
            const uint32_t n = r.u32();
            for (uint32_t i = 0; i <= n; ++i) r.u32();
            break;
        }
        case 0x11: r.u32(); r.u32(); break;
        case 0x1c: {
            const uint32_t n = r.u32();
            for (uint32_t i = 0; i < n; ++i) r.valType();
            break;
        }
        case 0xd0: r.byte(); break;
        case 0x41: r.sleb(32); break;
        case 0x42: r.sleb(64); break;
        case 0x43: r.at += 4; break;
        case 0x44: r.at += 8; break;
        case 0x3f: case 0x40: r.byte(); break;
        default:
            if (op >= 0x28 && op <= 0x3e) {   // memarg
                r.u32();
                r.u32();
            } else if (op >= 0xfc00) {
                const uint32_t sub = op - 0xfc00;
                switch (sub) {
                    case 8: r.u32(); r.byte(); break;
                    case 9: case 13: case 15: case 16: case 17: r.u32(); break;
                    case 10: r.byte(); r.byte(); break;
                    case 11: r.byte(); break;
                    case 12: case 14: r.u32(); r.u32(); break;
                    default: if (sub > 7) Reader::fail("unknown instruction 0xfc " + std::to_string(sub));
                }
            } else {
                const bool plain = op == 0x00 || op == 0x01 || op == 0x05 || op == 0x0b || op == 0x0f || op == 0x1a || op == 0x1b || op == 0xd1 ||
                                   (op >= 0x45 && op <= 0xc4);
                if (!plain) Reader::fail(op == 0xfd ? "SIMD isn't supported" : "unknown instruction " + std::to_string(op));
            }
    }
}

uint32_t readOp(Reader& r) {
    const uint8_t b = r.byte();
    if (b == 0xfc) return 0xfc00 + r.u32();
    if (b == 0xfd) Reader::fail("SIMD isn't supported");
    if (b == 0xfe) Reader::fail("threads aren't supported");
    return b;
}

}  // namespace

struct CompiledFunction;
std::shared_ptr<CompiledFunction> compileFunction(const Module& m, uint32_t index);

std::shared_ptr<Module> compile(std::string bytes, std::string& error) {
    auto m = std::make_shared<Module>();
    m->bytes = std::move(bytes);
    try {
        const std::string& b = m->bytes;
        if (b.size() < 8 || b.compare(0, 4, std::string("\0asm", 4)) != 0) Reader::fail("not a WebAssembly module (no \\0asm)");
        if (b.compare(4, 4, std::string("\x01\0\0\0", 4)) != 0) Reader::fail("unsupported version");
        Reader r(b, 8, b.size());
        int last = 0;
        std::vector<uint32_t> defined_types;
        while (!r.done()) {
            const uint8_t id = r.byte();
            const uint32_t size = r.u32();
            if (size > r.end - r.at) Reader::fail("section too large");
            Reader s(b, r.at, r.at + size);
            r.at += size;
            if (id != 0) {
                // (datacount, 12, goes between import... in practice before code)
                const int order = id == 12 ? 95 : id * 10;
                if (order <= last) Reader::fail("sections out of order");
                last = order;
            }
            switch (id) {
                case 0: {
                    std::string name = s.name();
                    m->custom.emplace_back(std::move(name), b.substr(s.at, s.end - s.at));
                    s.at = s.end;
                    break;
                }
                case 1: {
                    const uint32_t n = s.u32();
                    for (uint32_t i = 0; i < n; ++i) {
                        const uint8_t form = s.byte();
                        if (form != 0x60) Reader::fail(form == 0x5e || form == 0x5f || form == 0x4e ? "GC types aren't supported" : "invalid function type");
                        FuncType t;
                        for (uint32_t k = s.u32(); k > 0; --k) t.params.push_back(s.valType());
                        for (uint32_t k = s.u32(); k > 0; --k) t.results.push_back(s.valType());
                        m->types.push_back(std::move(t));
                    }
                    break;
                }
                case 2: {
                    const uint32_t n = s.u32();
                    for (uint32_t i = 0; i < n; ++i) {
                        Import im;
                        im.module = s.name();
                        im.name = s.name();
                        im.kind = s.byte();
                        switch (im.kind) {
                            case KFunc:
                                im.type = s.u32();
                                if (im.type >= m->types.size()) Reader::fail("unknown type");
                                m->func_types.push_back(im.type);
                                ++m->imported_funcs;
                                break;
                            case KTable:
                                im.elem_type = s.valType();
                                im.limits = s.limits(false);
                                m->table_types.push_back(im.elem_type);
                                ++m->imported_tables;
                                break;
                            case KMemory:
                                im.limits = s.limits(true);
                                ++m->imported_memories;
                                break;
                            case KGlobal:
                                im.value_type = s.valType();
                                im.mut = s.byte() == 1;
                                m->global_types.emplace_back(im.value_type, im.mut);
                                ++m->imported_globals;
                                break;
                            default: Reader::fail(im.kind == 4 ? "exception tags aren't supported" : "invalid import kind");
                        }
                        m->imports.push_back(std::move(im));
                    }
                    break;
                }
                case 3: {
                    const uint32_t n = s.u32();
                    for (uint32_t i = 0; i < n; ++i) {
                        const uint32_t t = s.u32();
                        if (t >= m->types.size()) Reader::fail("unknown type");
                        m->func_types.push_back(t);
                        defined_types.push_back(t);
                    }
                    break;
                }
                case 4: {
                    const uint32_t n = s.u32();
                    for (uint32_t i = 0; i < n; ++i) {
                        TableDef t;
                        t.elem_type = s.valType();
                        t.limits = s.limits(false);
                        m->table_types.push_back(t.elem_type);
                        m->tables.push_back(t);
                    }
                    break;
                }
                case 5: {
                    const uint32_t n = s.u32();
                    for (uint32_t i = 0; i < n; ++i) m->memories.push_back(s.limits(true));
                    if (m->memories.size() + m->imported_memories > 1) Reader::fail("multiple memories");
                    break;
                }
                case 6: {
                    const uint32_t n = s.u32();
                    for (uint32_t i = 0; i < n; ++i) {
                        GlobalDef g;
                        g.type = s.valType();
                        g.mut = s.byte() == 1;
                        g.init = s.constExpr();
                        m->global_types.emplace_back(g.type, g.mut);
                        m->globals.push_back(std::move(g));
                    }
                    break;
                }
                case 7: {
                    const uint32_t n = s.u32();
                    for (uint32_t i = 0; i < n; ++i) {
                        Export e;
                        e.name = s.name();
                        e.kind = s.byte();
                        e.index = s.u32();
                        if (e.kind > KGlobal) Reader::fail("invalid export kind");
                        for (const Export& o : m->exports)
                            if (o.name == e.name) Reader::fail("duplicate export name");
                        m->exports.push_back(std::move(e));
                    }
                    break;
                }
                case 8: m->start = s.u32(); break;
                case 9: {
                    const uint32_t n = s.u32();
                    for (uint32_t i = 0; i < n; ++i) {
                        ElemSegment e;
                        const uint32_t flags = s.u32();
                        if (flags > 7) Reader::fail("invalid element segment");
                        e.mode = (flags & 1) ? ((flags & 2) ? ElemSegment::Declarative : ElemSegment::Passive) : ElemSegment::Active;
                        if (e.mode == ElemSegment::Active) {
                            if (flags & 2) e.table = s.u32();
                            e.offset = s.constExpr();
                        }
                        const bool exprs = flags & 4;
                        if (flags & 3) {
                            if (exprs) s.valType();
                            else if (s.byte() != 0) Reader::fail("invalid element kind");
                        }
                        for (uint32_t k = s.u32(); k > 0; --k) {
                            if (exprs) {
                                e.items.push_back(s.constExpr());
                            } else {
                                // A function index, as the expression ref.func would be.
                                const uint32_t f = s.u32();
                                ConstExpr x{0xd2};
                                uint32_t v = f;
                                do {
                                    uint8_t byte = v & 0x7f;
                                    v >>= 7;
                                    if (v) byte |= 0x80;
                                    x.push_back(byte);
                                } while (v);
                                x.push_back(0x0b);
                                e.items.push_back(std::move(x));
                            }
                        }
                        m->elems.push_back(std::move(e));
                    }
                    break;
                }
                case 10: {
                    const uint32_t n = s.u32();
                    if (n != defined_types.size()) Reader::fail("function and code section have inconsistent lengths");
                    for (uint32_t i = 0; i < n; ++i) {
                        const uint32_t size2 = s.u32();
                        if (size2 > s.end - s.at) Reader::fail("unexpected end");
                        Reader f(b, s.at, s.at + size2);
                        s.at += size2;
                        Code c;
                        c.type = defined_types[i];
                        uint64_t total = 0;
                        for (uint32_t k = f.u32(); k > 0; --k) {
                            const uint32_t count = f.u32();
                            const uint8_t t = f.valType();
                            total += count;
                            if (total > 50000) Reader::fail("too many locals");
                            c.locals.insert(c.locals.end(), count, t);
                        }
                        c.start = f.at;
                        c.end = f.end;
                        m->codes.push_back(std::move(c));
                    }
                    break;
                }
                case 11: {
                    const uint32_t n = s.u32();
                    for (uint32_t i = 0; i < n; ++i) {
                        DataSegment d;
                        const uint32_t flags = s.u32();
                        if (flags > 2) Reader::fail("invalid data segment");
                        d.active = flags != 1;
                        if (flags == 2) d.memory = s.u32();
                        if (d.active) d.offset = s.constExpr();
                        d.size = s.u32();
                        if (d.size > s.end - s.at) Reader::fail("unexpected end");
                        d.start = s.at;
                        s.at += d.size;
                        m->datas.push_back(std::move(d));
                    }
                    break;
                }
                case 12: s.u32(); break;
                case 13: Reader::fail("exception tags aren't supported");
                default: Reader::fail("unknown section " + std::to_string(id));
            }
            if (!s.done()) Reader::fail("section size mismatch");
        }
        if (defined_types.size() != m->codes.size()) Reader::fail("function and code section have inconsistent lengths");
        m->compiled.reserve(m->codes.size());
        for (size_t i = 0; i < m->codes.size(); ++i) m->compiled.push_back(compileFunction(*m, static_cast<uint32_t>(m->imported_funcs + i)));
        const auto check = [&](uint32_t idx, size_t count, const char* what) {
            if (idx >= count) Reader::fail(std::string("unknown ") + what);
        };
        for (const Export& e : m->exports) {
            if (e.kind == KFunc) check(e.index, m->func_types.size(), "function");
            if (e.kind == KTable) check(e.index, m->table_types.size(), "table");
            if (e.kind == KMemory) check(e.index, m->memories.size() + m->imported_memories, "memory");
            if (e.kind == KGlobal) check(e.index, m->global_types.size(), "global");
        }
        if (m->start) check(*m->start, m->func_types.size(), "start function");
    } catch (const DecodeError& e) {
        error = e.why;
        return nullptr;
    }
    return m;
}

int64_t Memory::grow(uint64_t delta) {
    const uint64_t old = pages();
    const uint64_t limit = std::min(max.value_or(kMaxPages), kMaxPages);
    if (delta > limit || old + delta > limit) return -1;
    try {
        // (The buffer there was is detached, even when nothing's added: by that, code that
        // kept a view of it knows to make another. wasm-bindgen's, in Rapier.)
        auto next = std::make_shared<BufferData>();
        if (delta) data->bytes.resize((old + delta) * kPage, 0);
        next->bytes = std::move(data->bytes);
        data->bytes = {};
        data->detached = true;
        data = std::move(next);
    } catch (...) {
        return -1;
    }
    return static_cast<int64_t>(old);
}

namespace {

[[noreturn]] void trap(const char* why) { throw Trap{why}; }

template <class T> T bitsTo(uint64_t v) {
    if constexpr (sizeof(T) == 4) return std::bit_cast<T>(static_cast<uint32_t>(v));
    else return std::bit_cast<T>(v);
}
inline uint64_t fbits(float f) { return std::bit_cast<uint32_t>(f); }
inline uint64_t dbits(double d) { return std::bit_cast<uint64_t>(d); }
inline uint64_t u32bits(uint32_t v) { return v; }

template <class F> F wasmMin(F a, F b) {
    if (std::isnan(a) || std::isnan(b)) return std::numeric_limits<F>::quiet_NaN();
    if (a == 0 && b == 0) return std::signbit(a) ? a : b;
    return a < b ? a : b;
}
template <class F> F wasmMax(F a, F b) {
    if (std::isnan(a) || std::isnan(b)) return std::numeric_limits<F>::quiet_NaN();
    if (a == 0 && b == 0) return std::signbit(a) ? b : a;
    return a > b ? a : b;
}
template <class F> F nearest(F a) { return std::nearbyint(a); }

// float → integer: trapping, or saturating.
template <class I, class F> I truncChecked(F f) {
    if (std::isnan(f)) trap("invalid conversion to integer");
    const F t = std::trunc(f);
    // The bounds as F: exactly representable powers of two.
    const F lo = std::is_signed_v<I> ? -std::ldexp(F(1), static_cast<int>(sizeof(I) * 8 - 1)) : F(0);
    const F hi = std::ldexp(F(1), static_cast<int>(sizeof(I) * 8 - (std::is_signed_v<I> ? 1 : 0)));
    if (t < lo || t >= hi) trap("integer overflow");
    return static_cast<I>(t);
}
template <class I, class F> I truncSat(F f) {
    if (std::isnan(f)) return 0;
    const F lo = std::is_signed_v<I> ? -std::ldexp(F(1), static_cast<int>(sizeof(I) * 8 - 1)) : F(0);
    const F hi = std::ldexp(F(1), static_cast<int>(sizeof(I) * 8 - (std::is_signed_v<I> ? 1 : 0)));
    if (f < lo) return std::numeric_limits<I>::min();
    if (f >= hi) return std::numeric_limits<I>::max();
    return static_cast<I>(std::trunc(f));
}

struct Label {
    uint32_t cont;     // where a branch to it goes (offset in the function)
    uint32_t height;   // the value stack's height when it was entered (less its parameters)
    uint32_t arity;    // how many values a branch to it carries
};

constexpr size_t kMaxDepth = 4000;
thread_local size_t g_depth = 0;

}  // namespace

uint64_t Instance::evalConst(const ConstExpr& e, Ref* ref) {
    std::string holder(reinterpret_cast<const char*>(e.data()), e.size());
    Reader x(holder, 0, holder.size());
    std::vector<uint64_t> st;
    for (;;) {
        const uint8_t op = x.byte();
        if (op == 0x0b) break;
        switch (op) {
            case 0x41: st.push_back(u32bits(static_cast<uint32_t>(x.sleb(32)))); break;
            case 0x42: st.push_back(static_cast<uint64_t>(x.sleb(64))); break;
            case 0x43: { uint32_t v; std::memcpy(&v, holder.data() + x.at, 4); x.at += 4; st.push_back(v); break; }
            case 0x44: { uint64_t v; std::memcpy(&v, holder.data() + x.at, 8); x.at += 8; st.push_back(v); break; }
            case 0x23: {
                const uint32_t g = x.u32();
                if (g >= globals.size()) trap("unknown global");
                st.push_back(globals[g]->value);
                break;
            }
            case 0xd0:
                x.byte();
                if (ref) *ref = Ref{};
                st.push_back(0);
                break;
            case 0xd2: {
                const uint32_t f = x.u32();
                if (ref) *ref = Ref{this, f, false, nullptr};
                st.push_back(f);
                break;
            }
            case 0x6a: case 0x6b: case 0x6c: {
                const uint32_t b = static_cast<uint32_t>(st.back()); st.pop_back();
                const uint32_t a = static_cast<uint32_t>(st.back());
                st.back() = op == 0x6a ? a + b : op == 0x6b ? a - b : a * b;
                break;
            }
            case 0x7c: case 0x7d: case 0x7e: {
                const uint64_t b = st.back(); st.pop_back();
                const uint64_t a = st.back();
                st.back() = op == 0x7c ? a + b : op == 0x7d ? a - b : a * b;
                break;
            }
            default: trap("constant expression required");
        }
    }
    return st.empty() ? 0 : st.back();
}

bool Instance::initialize(std::string& error) {
    try {
        dropped_elems.assign(module->elems.size(), false);
        dropped_datas.assign(module->datas.size(), false);
        // Bounds first, as instantiation checks them before writing any (then writes in order).
        for (size_t i = 0; i < module->elems.size(); ++i) {
            const ElemSegment& e = module->elems[i];
            if (e.mode == ElemSegment::Active) {
                if (e.table >= tables.size()) { error = "unknown table"; return false; }
                const uint64_t off = static_cast<uint32_t>(evalConst(e.offset));
                Table& t = *tables[e.table];
                if (off + e.items.size() > t.elems.size()) { error = "!out of bounds table access"; return false; }
                for (size_t k = 0; k < e.items.size(); ++k) {
                    Ref ref;
                    evalConst(e.items[k], &ref);
                    (void)0;   // (its own functions: the table's holder keeps this instance)
                    t.elems[off + k] = std::move(ref);
                }
            }
            if (e.mode != ElemSegment::Passive) dropped_elems[i] = true;
        }
        for (size_t i = 0; i < module->datas.size(); ++i) {
            const DataSegment& d = module->datas[i];
            if (!d.active) continue;
            if (d.memory >= memories.size()) { error = "unknown memory"; return false; }
            const uint64_t off = static_cast<uint32_t>(evalConst(d.offset));
            auto& bytes = memories[d.memory]->data->bytes;
            if (off + d.size > bytes.size()) { error = "!out of bounds memory access"; return false; }
            if (d.size) std::memcpy(bytes.data() + off, module->bytes.data() + d.start, d.size);
            dropped_datas[i] = true;
        }
        if (module->start) call(*module->start, {});
    } catch (const Trap& t) {
        error = "!" + t.message;
        return false;
    }
    return true;
}

// ── Compiled code ──
// Each function is turned, on its first call, into fixed-size instructions: immediates
// decoded, every branch's target and the stack height it leaves worked out (values are
// untyped 64-bit slots in one stack, locals first). Run by a switch over them; the bytes
// were read once instead of every time (decoding them each step ran 600 times slower
// than native).

namespace {

enum InternalOp : uint16_t {
    kFc = 0x100,          // + the 0xfc instruction's number
    kJmp = 0x200,         // to a
    kJmpIfZero,           // pop; to a if it's 0
    kBr,                  // keep `keep` values, the stack to height b, to a (b's bit 32: to a loop)
    kBrIf,                // pop; if not 0, as kBr
    kBrTable,             // pop an index; then `a` kBr entries and a default
    kReturn,              // the function's `keep` results to its frame's start
};

struct Insn {
    uint16_t op = 0;
    uint16_t keep = 0;
    uint32_t a = 0;
    uint64_t b = 0;
};

// How many values an instruction takes and leaves (those not worked out where they're made).
std::pair<int, int> stackEffect(uint32_t op) {
    if (op == 0x45 || op == 0x50) return {1, 1};
    if (op >= 0x46 && op <= 0x66) return {2, 1};
    if ((op >= 0x67 && op <= 0x69) || (op >= 0x79 && op <= 0x7b) || (op >= 0x8b && op <= 0x91) || (op >= 0x99 && op <= 0x9f) || (op >= 0xa7 && op <= 0xc4))
        return {1, 1};
    if ((op >= 0x6a && op <= 0x78) || (op >= 0x7c && op <= 0x8a) || (op >= 0x92 && op <= 0x98) || (op >= 0xa0 && op <= 0xa6)) return {2, 1};
    if (op >= 0x28 && op <= 0x35) return {1, 1};
    if (op >= 0x36 && op <= 0x3e) return {2, 0};
    switch (op) {
        case 0x3f: return {0, 1};
        case 0x40: return {1, 1};
        case 0x41: case 0x42: case 0x43: case 0x44: return {0, 1};
        case 0x1a: return {1, 0};
        case 0x1b: case 0x1c: return {3, 1};
        case 0x20: return {0, 1};
        case 0x21: return {1, 0};
        case 0x22: return {1, 1};
        case 0x23: return {0, 1};
        case 0x24: return {1, 0};
        case 0x25: return {1, 1};
        case 0x26: return {2, 0};
        case 0xd0: case 0xd2: return {0, 1};
        case 0xd1: return {1, 1};
        case 0x01: return {0, 0};
        default: break;
    }
    if (op >= 0xfc00 && op <= 0xfc07) return {1, 1};
    switch (op - 0xfc00) {
        case 8: case 10: case 11: case 12: case 14: case 17: return {3, 0};
        case 9: case 13: return {0, 0};
        case 15: return {2, 1};
        case 16: return {0, 1};
        default: break;
    }
    return {-1, -1};
}

}  // namespace

struct CompiledFunction {
    std::vector<Insn> code;
    uint32_t locals = 0;      // params and declared locals
    uint32_t max_height = 0;  // the most slots it uses, locals included
};

std::shared_ptr<CompiledFunction> compileFunction(const Module& m, uint32_t index) {
    const Code& c = m.codes[index - m.imported_funcs];
    const FuncType& type = m.types[c.type];
    auto out = std::make_shared<CompiledFunction>();
    out->locals = static_cast<uint32_t>(type.params.size() + c.locals.size());
    std::vector<Insn>& code = out->code;
    Reader r(m.bytes, c.start, c.end);

    struct Ctrl {
        enum Kind { Func, Block, Loop, If } kind;
        uint32_t height;       // below its parameters
        uint32_t params, results;
        uint32_t loop_pc = 0;
        std::vector<uint32_t> fixups;   // branches to its end
        int64_t else_fixup = -1;        // an if's jump past its then
        bool unreachable = false;
    };
    std::vector<Ctrl> ctrl;
    uint32_t h = out->locals;
    ctrl.push_back(Ctrl{Ctrl::Func, h, 0, static_cast<uint32_t>(type.results.size())});
    uint32_t dead_depth = 0;   // blocks opened inside unreachable code
    const auto bump = [&] { out->max_height = std::max(out->max_height, h); };
    bump();
    const auto blockType = [&](uint32_t& params, uint32_t& results) {
        const uint8_t b = r.p[r.at];
        if (b == 0x40) { ++r.at; params = results = 0; return; }
        if (b == I32 || b == I64 || b == F32 || b == F64 || b == FuncRef || b == ExternRef) { ++r.at; params = 0; results = 1; return; }
        const int64_t t = r.sleb(33);
        if (t < 0 || static_cast<size_t>(t) >= m.types.size()) Reader::fail("unknown type");
        params = static_cast<uint32_t>(m.types[static_cast<size_t>(t)].params.size());
        results = static_cast<uint32_t>(m.types[static_cast<size_t>(t)].results.size());
    };
    const auto need = [&](uint32_t n) {
        if (h < ctrl.back().height + n) Reader::fail("type mismatch: not enough values on the stack");
    };
    // A branch to the label `depth` out.
    const auto branch = [&](uint16_t op, uint32_t depth) {
        if (depth >= ctrl.size()) Reader::fail("unknown label");
        Ctrl& t = ctrl[ctrl.size() - 1 - depth];
        Insn i;
        i.op = op;
        if (t.kind == Ctrl::Func) {   // a return
            i.keep = static_cast<uint16_t>(t.results);
            i.b = 0xffffffffu;   // (marks a return)
            need(t.results);
            code.push_back(i);
            return;
        }
        const uint32_t arity = t.kind == Ctrl::Loop ? t.params : t.results;
        need(arity);
        i.keep = static_cast<uint16_t>(arity);
        i.b = t.height | (t.kind == Ctrl::Loop ? (1ull << 32) : 0);
        if (t.kind == Ctrl::Loop) i.a = t.loop_pc;
        else t.fixups.push_back(static_cast<uint32_t>(code.size()));
        code.push_back(i);
    };
    const auto deadAfter = [&] {
        ctrl.back().unreachable = true;
        h = ctrl.back().height;
    };

    for (;;) {
        if (r.done()) Reader::fail("function body has no end");
        uint32_t op = readOp(r);
        if (ctrl.back().unreachable) {
            // Not run: only its structure matters.
            if (op == 0x02 || op == 0x03 || op == 0x04) {
                skipImmediates(r, op);
                ++dead_depth;
                continue;
            }
            if (dead_depth > 0) {
                if (op == 0x0b) --dead_depth;
                else skipImmediates(r, op);
                continue;
            }
            if (op != 0x05 && op != 0x0b) {
                skipImmediates(r, op);
                continue;
            }
        }
        switch (op) {
            case 0x00: code.push_back(Insn{0x00}); deadAfter(); break;
            case 0x01: break;
            case 0x02: case 0x03: {
                uint32_t params, results;
                blockType(params, results);
                need(params);
                ctrl.push_back(Ctrl{op == 0x03 ? Ctrl::Loop : Ctrl::Block, h - params, params, results, static_cast<uint32_t>(code.size())});
                break;
            }
            case 0x04: {
                uint32_t params, results;
                blockType(params, results);
                need(1);
                --h;
                need(params);
                Ctrl c{Ctrl::If, h - params, params, results};
                c.else_fixup = static_cast<int64_t>(code.size());
                code.push_back(Insn{kJmpIfZero});
                ctrl.push_back(std::move(c));
                break;
            }
            case 0x05: {
                Ctrl& c = ctrl.back();
                if (c.kind != Ctrl::If || c.else_fixup < 0) Reader::fail("else without if");
                if (!c.unreachable && h != c.height + c.results) Reader::fail("type mismatch at else");
                c.fixups.push_back(static_cast<uint32_t>(code.size()));
                code.push_back(Insn{kJmp});
                code[static_cast<size_t>(c.else_fixup)].a = static_cast<uint32_t>(code.size());
                c.else_fixup = -2;   // (had its else)
                c.unreachable = false;
                h = c.height + c.params;
                break;
            }
            case 0x0b: {
                Ctrl c = std::move(ctrl.back());
                if (!c.unreachable && h != c.height + c.results) Reader::fail("type mismatch at end");
                if (c.kind == Ctrl::Func) {
                    Insn i{kReturn};
                    i.keep = static_cast<uint16_t>(c.results);
                    code.push_back(i);
                    if (!r.done()) Reader::fail("instructions after the function's end");
                    for (const uint32_t f : c.fixups) code[f].a = static_cast<uint32_t>(code.size() - 1);
                    return out;
                }
                ctrl.pop_back();
                if (c.kind == Ctrl::If && c.else_fixup >= 0) {
                    if (c.params != c.results) Reader::fail("type mismatch: if without else");
                    code[static_cast<size_t>(c.else_fixup)].a = static_cast<uint32_t>(code.size());
                }
                for (const uint32_t f : c.fixups) code[f].a = static_cast<uint32_t>(code.size());
                h = c.height + c.results;
                bump();
                break;
            }
            case 0x0c: branch(kBr, r.u32()); deadAfter(); break;
            case 0x0d: need(1); --h; branch(kBrIf, r.u32()); break;
            case 0x0e: {
                need(1);
                --h;
                const uint32_t n = r.u32();
                if (n > 100000) Reader::fail("br_table too large");
                Insn i{kBrTable};
                i.a = n;
                code.push_back(i);
                for (uint32_t k = 0; k <= n; ++k) branch(kBr, r.u32());
                deadAfter();
                break;
            }
            case 0x0f: branch(kBr, static_cast<uint32_t>(ctrl.size() - 1)); deadAfter(); break;
            case 0x10: case 0x11: {
                Insn i{static_cast<uint16_t>(op)};
                const FuncType* t;
                if (op == 0x10) {
                    i.a = r.u32();
                    if (i.a >= m.func_types.size()) Reader::fail("unknown function");
                    t = &m.types[m.func_types[i.a]];
                } else {
                    i.a = r.u32();
                    i.b = r.u32();
                    if (i.a >= m.types.size()) Reader::fail("unknown type");
                    if (i.b >= m.table_types.size()) Reader::fail("unknown table");
                    t = &m.types[i.a];
                    need(1);
                    --h;
                }
                need(static_cast<uint32_t>(t->params.size()));
                h -= static_cast<uint32_t>(t->params.size());
                h += static_cast<uint32_t>(t->results.size());
                bump();
                code.push_back(i);
                break;
            }
            default: {
                const auto [pops, pushes] = stackEffect(op);
                if (pops < 0) Reader::fail("unknown instruction");
                Insn i{static_cast<uint16_t>(op >= 0xfc00 ? kFc + (op - 0xfc00) : op)};
                switch (op) {
                    case 0x1c: for (uint32_t n = r.u32(); n > 0; --n) r.valType(); i.op = 0x1b; break;
                    case 0x20: case 0x21: case 0x22:
                        i.a = r.u32();
                        if (i.a >= out->locals) Reader::fail("unknown local");
                        break;
                    case 0x23: case 0x24:
                        i.a = r.u32();
                        if (i.a >= m.global_types.size()) Reader::fail("unknown global");
                        if (op == 0x24 && !m.global_types[i.a].second) Reader::fail("global is immutable");
                        break;
                    case 0x25: case 0x26: case 0xd2: i.a = r.u32(); break;
                    case 0xd0: r.byte(); break;
                    case 0x41: i.b = static_cast<uint32_t>(r.sleb(32)); break;
                    case 0x42: i.b = static_cast<uint64_t>(r.sleb(64)); break;
                    case 0x43: if (r.at + 4 > r.end) Reader::fail("unexpected end"); std::memcpy(&i.b, r.p + r.at, 4); r.at += 4; break;
                    case 0x44: if (r.at + 8 > r.end) Reader::fail("unexpected end"); std::memcpy(&i.b, r.p + r.at, 8); r.at += 8; break;
                    case 0x3f: case 0x40: r.byte(); if (m.memories.size() + m.imported_memories == 0) Reader::fail("unknown memory"); break;
                    default:
                        if (op >= 0x28 && op <= 0x3e) {
                            r.u32();
                            i.b = r.u32();
                            if (m.memories.size() + m.imported_memories == 0) Reader::fail("unknown memory");
                        } else if (op >= 0xfc00) {
                            switch (op - 0xfc00) {
                                case 8: i.a = r.u32(); r.byte(); break;             // memory.init: segment
                                case 9: case 13: i.a = r.u32(); break;              // data.drop, elem.drop
                                case 10: r.byte(); r.byte(); break;                 // memory.copy
                                case 11: r.byte(); break;                           // memory.fill
                                case 12: case 14: i.a = r.u32(); i.b = r.u32(); break;   // table.init (segment, table), table.copy (to, from)
                                case 15: case 16: case 17: i.a = r.u32(); break;    // table.grow, size, fill
                                default: break;
                            }
                        }
                }
                need(static_cast<uint32_t>(pops));
                h = h - static_cast<uint32_t>(pops) + static_cast<uint32_t>(pushes);
                bump();
                code.push_back(i);
            }
        }
    }
}

namespace {

thread_local std::vector<uint64_t> g_stack;
thread_local size_t g_top = 0;   // the first slot not in use
constexpr size_t kStackSlots = 1 << 20;

}  // namespace

std::vector<uint64_t> Instance::call(uint32_t func, const std::vector<uint64_t>& args) {
    if (func < module->imported_funcs) {
        if (func < linked_funcs.size() && linked_funcs[func].first) return linked_funcs[func].first->call(linked_funcs[func].second, args);
        return host_funcs[func](args);
    }
    if (g_stack.size() < kStackSlots) g_stack.resize(kStackSlots);
    const size_t base = g_top;
    if (base + args.size() + 1 >= g_stack.size()) trap("call stack exhausted");
    std::copy(args.begin(), args.end(), g_stack.begin() + static_cast<ptrdiff_t>(base));
    struct Restore { size_t at; ~Restore() { g_top = at; } } restore{base};
    run(func, base);
    const size_t n = typeOf(func).results.size();
    return std::vector<uint64_t>(g_stack.begin() + static_cast<ptrdiff_t>(base), g_stack.begin() + static_cast<ptrdiff_t>(base + n));
}

// Runs a function of this module whose arguments are at `fp` on the stack; leaves its
// results there.
void Instance::run(uint32_t func, size_t fp) {
    if (g_depth >= kMaxDepth) trap("call stack exhausted");
    rt->step();
    ++g_depth;
    struct Down { ~Down() { --g_depth; } } down;
    const CompiledFunction& cf = *module->compiled[func - module->imported_funcs];
    if (fp + cf.max_height + 8 >= g_stack.size()) trap("call stack exhausted");
    const FuncType& type = typeOf(func);
    uint64_t* const frame = g_stack.data() + fp;
    std::fill(frame + type.params.size(), frame + cf.locals, 0);
    uint64_t* sp = frame + cf.locals;
    const Insn* const code = cf.code.data();
    const Insn* ip = code;

    Memory* mem = memories.empty() ? nullptr : memories[0].get();
    uint8_t* mbase = mem ? mem->data->bytes.data() : nullptr;
    uint64_t msize = mem ? mem->data->bytes.size() : 0;
    const auto refreshMemory = [&] {
        mbase = mem ? mem->data->bytes.data() : nullptr;
        msize = mem ? mem->data->bytes.size() : 0;
    };
    const auto at = [&](uint64_t width, uint64_t offset, uint64_t base_addr) -> uint8_t* {
        const uint64_t ea = static_cast<uint32_t>(base_addr) + offset;
        if (ea + width > msize) trap("memory access out of bounds");
        return mbase + ea;
    };
    // A call from here: its arguments are the top of the stack, its frame starts there.
    const auto callFrom = [&](uint32_t f, const FuncType& t) {
        uint64_t* args = sp - t.params.size();
        const size_t callee_fp = static_cast<size_t>(args - g_stack.data());
        if (f < module->imported_funcs) {
            std::vector<uint64_t> a(args, sp);
            g_top = static_cast<size_t>(sp - g_stack.data());
            std::vector<uint64_t> res = call(f, a);
            res.resize(t.results.size(), 0);
            std::copy(res.begin(), res.end(), args);
        } else {
            g_top = callee_fp;
            run(f, callee_fp);
        }
        sp = args + t.results.size();
        refreshMemory();
    };
    const auto doBranch = [&](const Insn& i) {
        if (i.b == 0xffffffffu) {   // a return
            std::memmove(frame, sp - i.keep, i.keep * sizeof(uint64_t));
            return false;
        }
        uint64_t* to = frame + static_cast<uint32_t>(i.b);
        if (i.keep && to != sp - i.keep) std::memmove(to, sp - i.keep, i.keep * sizeof(uint64_t));
        sp = to + i.keep;
        ip = code + i.a;
        if (i.b >> 32) rt->step();   // round a loop
        return true;
    };

#define POP() (*--sp)
#define TOP() (sp[-1])
#define I32(x) static_cast<uint64_t>(static_cast<uint32_t>(x))
#define BIN32(expr) { const uint32_t b = static_cast<uint32_t>(sp[-1]); const uint32_t a = static_cast<uint32_t>(sp[-2]); --sp; sp[-1] = I32(expr); break; }
#define BIN64(expr) { const uint64_t b = sp[-1]; const uint64_t a = sp[-2]; --sp; sp[-1] = static_cast<uint64_t>(expr); break; }
#define CMP64(expr) { const uint64_t b = sp[-1]; const uint64_t a = sp[-2]; --sp; sp[-1] = (expr) ? 1 : 0; break; }
#define BINF32(expr) { const float b = bitsTo<float>(sp[-1]); const float a = bitsTo<float>(sp[-2]); --sp; sp[-1] = fbits(expr); break; }
#define BINF64(expr) { const double b = bitsTo<double>(sp[-1]); const double a = bitsTo<double>(sp[-2]); --sp; sp[-1] = dbits(expr); break; }
#define CMPF32(expr) { const float b = bitsTo<float>(sp[-1]); const float a = bitsTo<float>(sp[-2]); --sp; sp[-1] = (expr) ? 1 : 0; break; }
#define CMPF64(expr) { const double b = bitsTo<double>(sp[-1]); const double a = bitsTo<double>(sp[-2]); --sp; sp[-1] = (expr) ? 1 : 0; break; }
#define UNF32(expr) { const float a = bitsTo<float>(sp[-1]); sp[-1] = fbits(expr); break; }
#define UNF64(expr) { const double a = bitsTo<double>(sp[-1]); sp[-1] = dbits(expr); break; }
#define LOAD(T, width, conv) { const Insn& in = *(ip - 1); T v; std::memcpy(&v, at(width, in.b, sp[-1]), width); sp[-1] = conv; break; }
#define STORE(T, width) { const Insn& in = *(ip - 1); const T v = static_cast<T>(sp[-1]); std::memcpy(at(width, in.b, sp[-2]), &v, width); sp -= 2; break; }

    for (;;) {
        const Insn& in = *ip++;
        switch (in.op) {
            case 0x00: trap("unreachable");
            case kJmp: ip = code + in.a; break;
            case kJmpIfZero: if (!static_cast<uint32_t>(POP())) ip = code + in.a; break;
            case kBr: if (!doBranch(in)) return; break;
            case kBrIf: if (static_cast<uint32_t>(POP()) && !doBranch(in)) return; break;
            case kBrTable: {
                const uint32_t i = static_cast<uint32_t>(POP());
                const Insn& target = ip[std::min(i, in.a)];
                if (!doBranch(target)) return;
                break;
            }
            case kReturn:
                std::memmove(frame, sp - in.keep, in.keep * sizeof(uint64_t));
                return;
            case 0x10: callFrom(in.a, typeOf(in.a)); break;
            case 0x11: {
                const uint32_t i = static_cast<uint32_t>(POP());
                Table& t = *tables[static_cast<uint32_t>(in.b)];
                if (i >= t.elems.size()) trap("undefined element");
                const Ref ref = t.elems[i];
                if (ref.is_null || !ref.instance) trap("uninitialized element");
                if (ref.func >= ref.instance->module->func_types.size()) trap("unknown function");
                const FuncType& ft = module->types[in.a];
                if (ref.instance->typeOf(ref.func) != ft) trap("indirect call type mismatch");
                if (ref.instance == this) {
                    callFrom(ref.func, ft);
                } else {
                    uint64_t* args = sp - ft.params.size();
                    std::vector<uint64_t> a(args, sp);
                    g_top = static_cast<size_t>(sp - g_stack.data());
                    std::vector<uint64_t> res = ref.instance->call(ref.func, a);
                    res.resize(ft.results.size(), 0);
                    std::copy(res.begin(), res.end(), args);
                    sp = args + ft.results.size();
                    refreshMemory();
                }
                break;
            }
            case 0x1a: --sp; break;
            case 0x1b: { const uint32_t c = static_cast<uint32_t>(sp[-1]); sp -= 2; if (!c) sp[-1] = sp[0]; break; }
            case 0x20: *sp++ = frame[in.a]; break;
            case 0x21: frame[in.a] = POP(); break;
            case 0x22: frame[in.a] = TOP(); break;
            case 0x23: *sp++ = globals[in.a]->value; break;
            case 0x24: globals[in.a]->value = POP(); break;
            case 0x25: case 0x26: {
                if (in.a >= tables.size()) trap("unknown table");
                Table& tb = *tables[in.a];
                if (in.op == 0x25) {
                    const uint32_t i = static_cast<uint32_t>(sp[-1]);
                    if (i >= tb.elems.size()) trap("out of bounds table access");
                    sp[-1] = tb.elems[i].is_null ? 0 : (static_cast<uint64_t>(tb.elems[i].func) | (1ull << 32));
                } else {
                    const uint64_t v = POP();
                    const uint32_t i = static_cast<uint32_t>(POP());
                    if (i >= tb.elems.size()) trap("out of bounds table access");
                    tb.elems[i] = (v >> 32) ? Ref{this, static_cast<uint32_t>(v), false, nullptr} : Ref{};
                }
                break;
            }
            case 0x28: LOAD(uint32_t, 4, v)
            case 0x29: LOAD(uint64_t, 8, v)
            case 0x2a: LOAD(uint32_t, 4, v)
            case 0x2b: LOAD(uint64_t, 8, v)
            case 0x2c: LOAD(int8_t, 1, I32(static_cast<int32_t>(v)))
            case 0x2d: LOAD(uint8_t, 1, v)
            case 0x2e: LOAD(int16_t, 2, I32(static_cast<int32_t>(v)))
            case 0x2f: LOAD(uint16_t, 2, v)
            case 0x30: LOAD(int8_t, 1, static_cast<uint64_t>(static_cast<int64_t>(v)))
            case 0x31: LOAD(uint8_t, 1, v)
            case 0x32: LOAD(int16_t, 2, static_cast<uint64_t>(static_cast<int64_t>(v)))
            case 0x33: LOAD(uint16_t, 2, v)
            case 0x34: LOAD(int32_t, 4, static_cast<uint64_t>(static_cast<int64_t>(v)))
            case 0x35: LOAD(uint32_t, 4, v)
            case 0x36: case 0x38: STORE(uint32_t, 4)
            case 0x37: case 0x39: STORE(uint64_t, 8)
            case 0x3a: case 0x3c: STORE(uint8_t, 1)
            case 0x3b: case 0x3d: STORE(uint16_t, 2)
            case 0x3e: STORE(uint32_t, 4)
            case 0x3f: *sp++ = I32(mem ? mem->pages() : 0); break;
            case 0x40: {
                const int64_t old = mem ? mem->grow(static_cast<uint32_t>(sp[-1])) : -1;
                sp[-1] = I32(static_cast<uint32_t>(static_cast<int32_t>(old)));
                refreshMemory();
                break;
            }
            case 0x41: case 0x42: case 0x43: case 0x44: *sp++ = in.b; break;

            case 0x45: sp[-1] = static_cast<uint32_t>(sp[-1]) == 0 ? 1 : 0; break;
            case 0x46: BIN32(a == b ? 1u : 0u)
            case 0x47: BIN32(a != b ? 1u : 0u)
            case 0x48: BIN32(static_cast<int32_t>(a) < static_cast<int32_t>(b) ? 1u : 0u)
            case 0x49: BIN32(a < b ? 1u : 0u)
            case 0x4a: BIN32(static_cast<int32_t>(a) > static_cast<int32_t>(b) ? 1u : 0u)
            case 0x4b: BIN32(a > b ? 1u : 0u)
            case 0x4c: BIN32(static_cast<int32_t>(a) <= static_cast<int32_t>(b) ? 1u : 0u)
            case 0x4d: BIN32(a <= b ? 1u : 0u)
            case 0x4e: BIN32(static_cast<int32_t>(a) >= static_cast<int32_t>(b) ? 1u : 0u)
            case 0x4f: BIN32(a >= b ? 1u : 0u)
            case 0x50: sp[-1] = sp[-1] == 0 ? 1 : 0; break;
            case 0x51: CMP64(a == b)
            case 0x52: CMP64(a != b)
            case 0x53: CMP64(static_cast<int64_t>(a) < static_cast<int64_t>(b))
            case 0x54: CMP64(a < b)
            case 0x55: CMP64(static_cast<int64_t>(a) > static_cast<int64_t>(b))
            case 0x56: CMP64(a > b)
            case 0x57: CMP64(static_cast<int64_t>(a) <= static_cast<int64_t>(b))
            case 0x58: CMP64(a <= b)
            case 0x59: CMP64(static_cast<int64_t>(a) >= static_cast<int64_t>(b))
            case 0x5a: CMP64(a >= b)
            case 0x5b: CMPF32(a == b)
            case 0x5c: CMPF32(a != b)
            case 0x5d: CMPF32(a < b)
            case 0x5e: CMPF32(a > b)
            case 0x5f: CMPF32(a <= b)
            case 0x60: CMPF32(a >= b)
            case 0x61: CMPF64(a == b)
            case 0x62: CMPF64(a != b)
            case 0x63: CMPF64(a < b)
            case 0x64: CMPF64(a > b)
            case 0x65: CMPF64(a <= b)
            case 0x66: CMPF64(a >= b)
            case 0x67: sp[-1] = static_cast<uint64_t>(std::countl_zero(static_cast<uint32_t>(sp[-1]))); break;
            case 0x68: sp[-1] = static_cast<uint64_t>(std::countr_zero(static_cast<uint32_t>(sp[-1]))); break;
            case 0x69: sp[-1] = static_cast<uint64_t>(std::popcount(static_cast<uint32_t>(sp[-1]))); break;
            case 0x6a: BIN32(a + b)
            case 0x6b: BIN32(a - b)
            case 0x6c: BIN32(a * b)
            case 0x6d: {
                const int32_t b = static_cast<int32_t>(sp[-1]), a = static_cast<int32_t>(sp[-2]);
                if (b == 0) trap("integer divide by zero");
                if (a == std::numeric_limits<int32_t>::min() && b == -1) trap("integer overflow");
                --sp;
                sp[-1] = I32(a / b);
                break;
            }
            case 0x6e: { const uint32_t b = static_cast<uint32_t>(sp[-1]), a = static_cast<uint32_t>(sp[-2]); if (!b) trap("integer divide by zero"); --sp; sp[-1] = a / b; break; }
            case 0x6f: {
                const int32_t b = static_cast<int32_t>(sp[-1]), a = static_cast<int32_t>(sp[-2]);
                if (b == 0) trap("integer divide by zero");
                --sp;
                sp[-1] = I32(b == -1 ? 0 : a % b);
                break;
            }
            case 0x70: { const uint32_t b = static_cast<uint32_t>(sp[-1]), a = static_cast<uint32_t>(sp[-2]); if (!b) trap("integer divide by zero"); --sp; sp[-1] = a % b; break; }
            case 0x71: BIN32(a & b)
            case 0x72: BIN32(a | b)
            case 0x73: BIN32(a ^ b)
            case 0x74: BIN32(a << (b & 31))
            case 0x75: BIN32(static_cast<uint32_t>(static_cast<int32_t>(a) >> (b & 31)))
            case 0x76: BIN32(a >> (b & 31))
            case 0x77: BIN32(std::rotl(a, static_cast<int>(b & 31)))
            case 0x78: BIN32(std::rotr(a, static_cast<int>(b & 31)))
            case 0x79: sp[-1] = static_cast<uint64_t>(std::countl_zero(sp[-1])); break;
            case 0x7a: sp[-1] = static_cast<uint64_t>(std::countr_zero(sp[-1])); break;
            case 0x7b: sp[-1] = static_cast<uint64_t>(std::popcount(sp[-1])); break;
            case 0x7c: BIN64(a + b)
            case 0x7d: BIN64(a - b)
            case 0x7e: BIN64(a * b)
            case 0x7f: {
                const int64_t b = static_cast<int64_t>(sp[-1]), a = static_cast<int64_t>(sp[-2]);
                if (b == 0) trap("integer divide by zero");
                if (a == std::numeric_limits<int64_t>::min() && b == -1) trap("integer overflow");
                --sp;
                sp[-1] = static_cast<uint64_t>(a / b);
                break;
            }
            case 0x80: { const uint64_t b = sp[-1], a = sp[-2]; if (!b) trap("integer divide by zero"); --sp; sp[-1] = a / b; break; }
            case 0x81: {
                const int64_t b = static_cast<int64_t>(sp[-1]), a = static_cast<int64_t>(sp[-2]);
                if (b == 0) trap("integer divide by zero");
                --sp;
                sp[-1] = b == -1 ? 0 : static_cast<uint64_t>(a % b);
                break;
            }
            case 0x82: { const uint64_t b = sp[-1], a = sp[-2]; if (!b) trap("integer divide by zero"); --sp; sp[-1] = a % b; break; }
            case 0x83: BIN64(a & b)
            case 0x84: BIN64(a | b)
            case 0x85: BIN64(a ^ b)
            case 0x86: BIN64(a << (b & 63))
            case 0x87: BIN64(static_cast<uint64_t>(static_cast<int64_t>(a) >> (b & 63)))
            case 0x88: BIN64(a >> (b & 63))
            case 0x89: BIN64(std::rotl(a, static_cast<int>(b & 63)))
            case 0x8a: BIN64(std::rotr(a, static_cast<int>(b & 63)))
            case 0x8b: UNF32(std::fabs(a))
            case 0x8c: UNF32(-a)
            case 0x8d: UNF32(std::ceil(a))
            case 0x8e: UNF32(std::floor(a))
            case 0x8f: UNF32(std::trunc(a))
            case 0x90: UNF32(nearest(a))
            case 0x91: UNF32(std::sqrt(a))
            case 0x92: BINF32(a + b)
            case 0x93: BINF32(a - b)
            case 0x94: BINF32(a * b)
            case 0x95: BINF32(a / b)
            case 0x96: BINF32(wasmMin(a, b))
            case 0x97: BINF32(wasmMax(a, b))
            case 0x98: BINF32(std::copysign(a, b))
            case 0x99: UNF64(std::fabs(a))
            case 0x9a: UNF64(-a)
            case 0x9b: UNF64(std::ceil(a))
            case 0x9c: UNF64(std::floor(a))
            case 0x9d: UNF64(std::trunc(a))
            case 0x9e: UNF64(nearest(a))
            case 0x9f: UNF64(std::sqrt(a))
            case 0xa0: BINF64(a + b)
            case 0xa1: BINF64(a - b)
            case 0xa2: BINF64(a * b)
            case 0xa3: BINF64(a / b)
            case 0xa4: BINF64(wasmMin(a, b))
            case 0xa5: BINF64(wasmMax(a, b))
            case 0xa6: BINF64(std::copysign(a, b))
            case 0xa7: sp[-1] = static_cast<uint32_t>(sp[-1]); break;
            case 0xa8: sp[-1] = I32(truncChecked<int32_t>(bitsTo<float>(sp[-1]))); break;
            case 0xa9: sp[-1] = truncChecked<uint32_t>(bitsTo<float>(sp[-1])); break;
            case 0xaa: sp[-1] = I32(truncChecked<int32_t>(bitsTo<double>(sp[-1]))); break;
            case 0xab: sp[-1] = truncChecked<uint32_t>(bitsTo<double>(sp[-1])); break;
            case 0xac: sp[-1] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(sp[-1]))); break;
            case 0xad: sp[-1] = static_cast<uint32_t>(sp[-1]); break;
            case 0xae: sp[-1] = static_cast<uint64_t>(truncChecked<int64_t>(bitsTo<float>(sp[-1]))); break;
            case 0xaf: sp[-1] = truncChecked<uint64_t>(bitsTo<float>(sp[-1])); break;
            case 0xb0: sp[-1] = static_cast<uint64_t>(truncChecked<int64_t>(bitsTo<double>(sp[-1]))); break;
            case 0xb1: sp[-1] = truncChecked<uint64_t>(bitsTo<double>(sp[-1])); break;
            case 0xb2: sp[-1] = fbits(static_cast<float>(static_cast<int32_t>(sp[-1]))); break;
            case 0xb3: sp[-1] = fbits(static_cast<float>(static_cast<uint32_t>(sp[-1]))); break;
            case 0xb4: sp[-1] = fbits(static_cast<float>(static_cast<int64_t>(sp[-1]))); break;
            case 0xb5: sp[-1] = fbits(static_cast<float>(sp[-1])); break;
            case 0xb6: sp[-1] = fbits(static_cast<float>(bitsTo<double>(sp[-1]))); break;
            case 0xb7: sp[-1] = dbits(static_cast<double>(static_cast<int32_t>(sp[-1]))); break;
            case 0xb8: sp[-1] = dbits(static_cast<double>(static_cast<uint32_t>(sp[-1]))); break;
            case 0xb9: sp[-1] = dbits(static_cast<double>(static_cast<int64_t>(sp[-1]))); break;
            case 0xba: sp[-1] = dbits(static_cast<double>(sp[-1])); break;
            case 0xbb: sp[-1] = dbits(static_cast<double>(bitsTo<float>(sp[-1]))); break;
            case 0xbc: case 0xbe: sp[-1] = static_cast<uint32_t>(sp[-1]); break;
            case 0xbd: case 0xbf: break;
            case 0xc0: sp[-1] = I32(static_cast<int32_t>(static_cast<int8_t>(sp[-1]))); break;
            case 0xc1: sp[-1] = I32(static_cast<int32_t>(static_cast<int16_t>(sp[-1]))); break;
            case 0xc2: sp[-1] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(sp[-1]))); break;
            case 0xc3: sp[-1] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(sp[-1]))); break;
            case 0xc4: sp[-1] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(sp[-1]))); break;
            case 0xd0: *sp++ = 0; break;
            case 0xd1: sp[-1] = sp[-1] == 0 ? 1 : 0; break;
            case 0xd2: *sp++ = static_cast<uint64_t>(in.a) | (1ull << 32); break;
            case kFc + 0: sp[-1] = I32(truncSat<int32_t>(bitsTo<float>(sp[-1]))); break;
            case kFc + 1: sp[-1] = truncSat<uint32_t>(bitsTo<float>(sp[-1])); break;
            case kFc + 2: sp[-1] = I32(truncSat<int32_t>(bitsTo<double>(sp[-1]))); break;
            case kFc + 3: sp[-1] = truncSat<uint32_t>(bitsTo<double>(sp[-1])); break;
            case kFc + 4: sp[-1] = static_cast<uint64_t>(truncSat<int64_t>(bitsTo<float>(sp[-1]))); break;
            case kFc + 5: sp[-1] = truncSat<uint64_t>(bitsTo<float>(sp[-1])); break;
            case kFc + 6: sp[-1] = static_cast<uint64_t>(truncSat<int64_t>(bitsTo<double>(sp[-1]))); break;
            case kFc + 7: sp[-1] = truncSat<uint64_t>(bitsTo<double>(sp[-1])); break;
            case kFc + 8: {   // memory.init
                const uint32_t seg = in.a;
                const uint64_t n = static_cast<uint32_t>(sp[-1]), s = static_cast<uint32_t>(sp[-2]), d = static_cast<uint32_t>(sp[-3]);
                sp -= 3;
                if (!mem || seg >= module->datas.size()) trap("unknown data segment");
                const DataSegment& ds = module->datas[seg];
                const uint64_t have = dropped_datas[seg] ? 0 : ds.size;
                if (s + n > have || d + n > msize) trap("memory access out of bounds");
                if (n) std::memcpy(mbase + d, module->bytes.data() + ds.start + s, n);
                break;
            }
            case kFc + 9: if (in.a < dropped_datas.size()) dropped_datas[in.a] = true; break;
            case kFc + 10: {   // memory.copy
                const uint64_t n = static_cast<uint32_t>(sp[-1]), s = static_cast<uint32_t>(sp[-2]), d = static_cast<uint32_t>(sp[-3]);
                sp -= 3;
                if (s + n > msize || d + n > msize) trap("memory access out of bounds");
                if (n) std::memmove(mbase + d, mbase + s, n);
                break;
            }
            case kFc + 11: {   // memory.fill
                const uint64_t n = static_cast<uint32_t>(sp[-1]);
                const uint8_t v = static_cast<uint8_t>(sp[-2]);
                const uint64_t d = static_cast<uint32_t>(sp[-3]);
                sp -= 3;
                if (d + n > msize) trap("memory access out of bounds");
                if (n) std::memset(mbase + d, v, n);
                break;
            }
            case kFc + 12: {   // table.init
                const uint32_t seg = in.a, t = static_cast<uint32_t>(in.b);
                const uint64_t n = static_cast<uint32_t>(sp[-1]), s = static_cast<uint32_t>(sp[-2]), d = static_cast<uint32_t>(sp[-3]);
                sp -= 3;
                if (seg >= module->elems.size() || t >= tables.size()) trap("unknown element segment");
                const ElemSegment& es = module->elems[seg];
                const uint64_t have = dropped_elems[seg] ? 0 : es.items.size();
                Table& tb = *tables[t];
                if (s + n > have || d + n > tb.elems.size()) trap("out of bounds table access");
                for (uint64_t k = 0; k < n; ++k) {
                    Ref ref;
                    evalConst(es.items[s + k], &ref);
                    tb.elems[d + k] = std::move(ref);
                }
                break;
            }
            case kFc + 13: if (in.a < dropped_elems.size()) dropped_elems[in.a] = true; break;
            case kFc + 14: {   // table.copy
                const uint32_t dt = in.a, st = static_cast<uint32_t>(in.b);
                const uint64_t n = static_cast<uint32_t>(sp[-1]), s = static_cast<uint32_t>(sp[-2]), d = static_cast<uint32_t>(sp[-3]);
                sp -= 3;
                if (dt >= tables.size() || st >= tables.size()) trap("unknown table");
                Table& to = *tables[dt];
                Table& from = *tables[st];
                if (s + n > from.elems.size() || d + n > to.elems.size()) trap("out of bounds table access");
                std::vector<Ref> part(from.elems.begin() + static_cast<ptrdiff_t>(s), from.elems.begin() + static_cast<ptrdiff_t>(s + n));
                std::copy(part.begin(), part.end(), to.elems.begin() + static_cast<ptrdiff_t>(d));
                break;
            }
            case kFc + 15: {   // table.grow
                const uint64_t n = static_cast<uint32_t>(sp[-1]);
                const uint64_t v = sp[-2];
                --sp;
                if (in.a >= tables.size()) trap("unknown table");
                Table& tb = *tables[in.a];
                const uint64_t old = tb.elems.size();
                if (old + n > tb.max.value_or(10'000'000) || old + n > 10'000'000) {
                    sp[-1] = I32(0xffffffffu);
                } else {
                    tb.elems.resize(old + n, (v >> 32) ? Ref{this, static_cast<uint32_t>(v), false, nullptr} : Ref{});
                    sp[-1] = I32(old);
                }
                break;
            }
            case kFc + 16: if (in.a >= tables.size()) trap("unknown table"); *sp++ = I32(tables[in.a]->elems.size()); break;
            case kFc + 17: {   // table.fill
                const uint64_t n = static_cast<uint32_t>(sp[-1]);
                const uint64_t v = sp[-2];
                const uint64_t d = static_cast<uint32_t>(sp[-3]);
                sp -= 3;
                if (in.a >= tables.size()) trap("unknown table");
                Table& tb = *tables[in.a];
                if (d + n > tb.elems.size()) trap("out of bounds table access");
                for (uint64_t k = 0; k < n; ++k) tb.elems[d + k] = (v >> 32) ? Ref{this, static_cast<uint32_t>(v), false, nullptr} : Ref{};
                break;
            }
            default: trap("unknown instruction");
        }
    }
#undef POP
#undef TOP
#undef I32
#undef BIN32
#undef BIN64
#undef CMP64
#undef BINF32
#undef BINF64
#undef CMPF32
#undef CMPF64
#undef UNF32
#undef UNF64
#undef LOAD
#undef STORE
}

}  // namespace fbx::xweb::js::wasm
