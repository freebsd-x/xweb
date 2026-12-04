#include "wasm.h"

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

// The side table: where each block ends, and each if's else.
void buildSideTable(const Module& m, Code& c) {
    const size_t n = c.end - c.start;
    c.ends.assign(n, 0);
    c.elses.assign(n, 0);
    Reader r(m.bytes, c.start, c.end);
    std::vector<uint32_t> open;
    for (;;) {
        if (r.done()) Reader::fail("function body has no end");
        const uint32_t at = static_cast<uint32_t>(r.at - c.start);
        const uint32_t op = readOp(r);
        skipImmediates(r, op);
        if (op == 0x02 || op == 0x03 || op == 0x04) {
            open.push_back(at);
        } else if (op == 0x05) {
            if (open.empty() || m.bytes[c.start + open.back()] != 0x04) Reader::fail("else without if");
            c.elses[open.back()] = at;
        } else if (op == 0x0b) {
            if (open.empty()) {
                if (!r.done()) Reader::fail("instructions after the function's end");
                break;
            }
            c.ends[open.back()] = at;
            open.pop_back();
        }
    }
}

}  // namespace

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
        for (Code& c : m->codes) buildSideTable(*m, c);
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
    if (delta) {
        try {
            data->bytes.resize((old + delta) * kPage, 0);
        } catch (...) {
            return -1;
        }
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

std::vector<uint64_t> Instance::call(uint32_t func, const std::vector<uint64_t>& args) {
    if (func < module->imported_funcs) {
        if (func < linked_funcs.size() && linked_funcs[func].first) return linked_funcs[func].first->call(linked_funcs[func].second, args);
        return host_funcs[func](args);
    }
    if (g_depth >= kMaxDepth) trap("call stack exhausted");
    rt->step();
    ++g_depth;
    struct Down { ~Down() { --g_depth; } } down;

    const Code& code = module->codes[func - module->imported_funcs];
    const FuncType& type = module->types[code.type];
    const std::string& mb = module->bytes;
    const uint8_t* base = reinterpret_cast<const uint8_t*>(mb.data()) + code.start;
    const uint32_t size = static_cast<uint32_t>(code.end - code.start);

    std::vector<uint64_t> locals(type.params.size() + code.locals.size(), 0);
    for (size_t i = 0; i < type.params.size() && i < args.size(); ++i) locals[i] = args[i];
    std::vector<uint64_t> st;
    st.reserve(64);
    std::vector<Label> labels;
    labels.reserve(16);

    Memory* mem = memories.empty() ? nullptr : memories[0].get();
    uint32_t pc = 0;

    const auto byteAt = [&]() -> uint8_t {
        if (pc >= size) trap("unexpected end");
        return base[pc++];
    };
    const auto uleb = [&]() -> uint32_t {
        uint32_t r = 0;
        int shift = 0;
        uint8_t b;
        do {
            b = byteAt();
            r |= static_cast<uint32_t>(b & 0x7f) << shift;
            shift += 7;
        } while (b & 0x80);
        return r;
    };
    const auto sleb = [&](int bits) -> int64_t {
        int64_t r = 0;
        int shift = 0;
        uint8_t b;
        do {
            b = byteAt();
            r |= static_cast<int64_t>(b & 0x7f) << shift;
            shift += 7;
        } while (b & 0x80);
        if (shift < 64 && (b & 0x40)) r |= -(static_cast<int64_t>(1) << shift);
        (void)bits;
        return r;
    };
    // A block type: how many values it takes, and gives.
    const auto blockType = [&](uint32_t& params, uint32_t& results) {
        const uint8_t b = base[pc];
        if (b == 0x40) { ++pc; params = 0; results = 0; return; }
        if (b == I32 || b == I64 || b == F32 || b == F64 || b == FuncRef || b == ExternRef) { ++pc; params = 0; results = 1; return; }
        const int64_t t = sleb(33);
        if (t < 0 || static_cast<size_t>(t) >= module->types.size()) trap("unknown type");
        params = static_cast<uint32_t>(module->types[static_cast<size_t>(t)].params.size());
        results = static_cast<uint32_t>(module->types[static_cast<size_t>(t)].results.size());
    };
    const auto pop = [&]() -> uint64_t {
        if (st.empty()) trap("value stack underflow");
        const uint64_t v = st.back();
        st.pop_back();
        return v;
    };
    // (Loops are marked by a label whose cont is the loop's own body; see below.)
    std::vector<bool> loop_label;
    loop_label.reserve(16);
    const auto doBranch = [&](uint32_t depth) -> bool {
        if (depth >= labels.size()) return false;   // out of the function
        const size_t idx = labels.size() - 1 - depth;
        const Label l = labels[idx];
        if (st.size() < static_cast<size_t>(l.height) + l.arity) trap("value stack underflow");
        if (l.arity) std::move(st.end() - l.arity, st.end(), st.begin() + l.height);
        st.resize(l.height + l.arity);
        pc = l.cont;
        const bool loop = loop_label[idx];
        labels.resize(idx + (loop ? 1 : 0));
        loop_label.resize(idx + (loop ? 1 : 0));
        if (loop) rt->step();
        return true;
    };

    const auto addr = [&](uint64_t width) -> uint8_t* {
        const uint32_t align = uleb();
        (void)align;
        const uint64_t offset = uleb();
        const uint64_t ea = static_cast<uint32_t>(pop()) + offset;
        if (!mem) trap("unknown memory");
        auto& bytes = mem->data->bytes;
        if (ea + width > bytes.size()) trap("memory access out of bounds");
        return bytes.data() + ea;
    };
    const auto storeAddr = [&](uint64_t width, uint64_t& value) -> uint8_t* {
        const uint32_t align = uleb();
        (void)align;
        const uint64_t offset = uleb();
        value = pop();
        const uint64_t ea = static_cast<uint32_t>(pop()) + offset;
        if (!mem) trap("unknown memory");
        auto& bytes = mem->data->bytes;
        if (ea + width > bytes.size()) trap("memory access out of bounds");
        return bytes.data() + ea;
    };
    const auto callFunction = [&](uint32_t f) {
        if (f >= module->func_types.size()) trap("unknown function");
        const FuncType& t = typeOf(f);
        if (st.size() < t.params.size()) trap("value stack underflow");
        std::vector<uint64_t> a(st.end() - static_cast<ptrdiff_t>(t.params.size()), st.end());
        st.resize(st.size() - t.params.size());
        std::vector<uint64_t> r = call(f, a);
        r.resize(t.results.size(), 0);
        st.insert(st.end(), r.begin(), r.end());
        mem = memories.empty() ? nullptr : memories[0].get();
    };

#define BIN_I32(expr) { const uint32_t b = static_cast<uint32_t>(pop()); const uint32_t a = static_cast<uint32_t>(pop()); st.push_back(u32bits(expr)); break; }
#define BIN_I64(expr) { const uint64_t b = pop(); const uint64_t a = pop(); st.push_back(static_cast<uint64_t>(expr)); break; }
#define CMP_I64(expr) { const uint64_t b = pop(); const uint64_t a = pop(); st.push_back((expr) ? 1 : 0); break; }
#define BIN_F32(expr) { const float b = bitsTo<float>(pop()); const float a = bitsTo<float>(pop()); st.push_back(fbits(expr)); break; }
#define BIN_F64(expr) { const double b = bitsTo<double>(pop()); const double a = bitsTo<double>(pop()); st.push_back(dbits(expr)); break; }
#define CMP_F32(expr) { const float b = bitsTo<float>(pop()); const float a = bitsTo<float>(pop()); st.push_back((expr) ? 1 : 0); break; }
#define CMP_F64(expr) { const double b = bitsTo<double>(pop()); const double a = bitsTo<double>(pop()); st.push_back((expr) ? 1 : 0); break; }
#define UN_F32(expr) { const float a = bitsTo<float>(pop()); st.push_back(fbits(expr)); break; }
#define UN_F64(expr) { const double a = bitsTo<double>(pop()); st.push_back(dbits(expr)); break; }

    for (;;) {
        if (pc >= size) break;
        const uint32_t at = pc;
        uint32_t op = byteAt();
        if (op == 0xfc) op = 0xfc00 + uleb();
        switch (op) {
            case 0x00: trap("unreachable");
            case 0x01: break;
            case 0x02: case 0x03: {
                uint32_t params, results;
                blockType(params, results);
                const bool loop = op == 0x03;
                if (st.size() < params) trap("value stack underflow");
                labels.push_back(Label{loop ? at : code.ends[at] + 1, static_cast<uint32_t>(st.size() - params), loop ? params : results});
                loop_label.push_back(loop);
                if (loop) labels.back().cont = pc;   // a branch to a loop goes to its body's start
                break;
            }
            case 0x04: {
                uint32_t params, results;
                blockType(params, results);
                const uint32_t cond = static_cast<uint32_t>(pop());
                if (st.size() < params) trap("value stack underflow");
                const uint32_t end = code.ends[at], els = code.elses[at];
                if (cond) {
                    labels.push_back(Label{end + 1, static_cast<uint32_t>(st.size() - params), results});
                    loop_label.push_back(false);
                } else if (els) {
                    pc = els + 1;
                    labels.push_back(Label{end + 1, static_cast<uint32_t>(st.size() - params), results});
                    loop_label.push_back(false);
                } else {
                    pc = end + 1;
                }
                break;
            }
            case 0x05:   // the end of an if's then: past its end
                if (!doBranch(0)) trap("else without if");
                break;
            case 0x0b:
                if (labels.empty()) { pc = size; break; }   // the function's end
                labels.pop_back();
                loop_label.pop_back();
                break;
            case 0x0c:
                if (!doBranch(uleb())) pc = size;
                break;
            case 0x0d: {
                const uint32_t depth = uleb();
                if (static_cast<uint32_t>(pop()) && !doBranch(depth)) pc = size;
                break;
            }
            case 0x0e: {
                const uint32_t n = uleb();
                const uint32_t i = static_cast<uint32_t>(st.empty() ? 0 : st.back());
                pop();
                uint32_t target = 0;
                for (uint32_t k = 0; k <= n; ++k) {
                    const uint32_t d = uleb();
                    if (k == i || k == n) {
                        target = d;
                        if (k == i) break;
                    }
                }
                if (!doBranch(target)) pc = size;
                break;
            }
            case 0x0f: pc = size; break;
            case 0x10: callFunction(uleb()); break;
            case 0x11: {
                const uint32_t type_index = uleb();
                const uint32_t table_index = uleb();
                const uint32_t i = static_cast<uint32_t>(pop());
                if (table_index >= tables.size()) trap("unknown table");
                Table& t = *tables[table_index];
                if (i >= t.elems.size()) trap("undefined element");
                const Ref ref = t.elems[i];
                if (ref.is_null || !ref.instance) trap("uninitialized element");
                if (type_index >= module->types.size() || ref.func >= ref.instance->module->func_types.size()) trap("unknown function");
                if (ref.instance->typeOf(ref.func) != module->types[type_index]) trap("indirect call type mismatch");
                if (ref.instance == this) {
                    callFunction(ref.func);
                } else {
                    const FuncType& ft = module->types[type_index];
                    if (st.size() < ft.params.size()) trap("value stack underflow");
                    std::vector<uint64_t> a(st.end() - static_cast<ptrdiff_t>(ft.params.size()), st.end());
                    st.resize(st.size() - ft.params.size());
                    std::vector<uint64_t> r = ref.instance->call(ref.func, a);
                    r.resize(ft.results.size(), 0);
                    st.insert(st.end(), r.begin(), r.end());
                }
                break;
            }
            case 0x1a: pop(); break;
            case 0x1b: case 0x1c: {
                if (op == 0x1c) for (uint32_t n = uleb(); n > 0; --n) byteAt();
                const uint32_t c = static_cast<uint32_t>(pop());
                const uint64_t b = pop();
                const uint64_t a = pop();
                st.push_back(c ? a : b);
                break;
            }
            case 0x20: { const uint32_t i = uleb(); if (i >= locals.size()) trap("unknown local"); st.push_back(locals[i]); break; }
            case 0x21: { const uint32_t i = uleb(); if (i >= locals.size()) trap("unknown local"); locals[i] = pop(); break; }
            case 0x22: { const uint32_t i = uleb(); if (i >= locals.size() || st.empty()) trap("unknown local"); locals[i] = st.back(); break; }
            case 0x23: { const uint32_t i = uleb(); if (i >= globals.size()) trap("unknown global"); st.push_back(globals[i]->value); break; }
            case 0x24: { const uint32_t i = uleb(); if (i >= globals.size()) trap("unknown global"); globals[i]->value = pop(); break; }
            case 0x25: case 0x26: {
                const uint32_t t = uleb();
                if (t >= tables.size()) trap("unknown table");
                Table& tb = *tables[t];
                if (op == 0x25) {
                    const uint32_t i = static_cast<uint32_t>(pop());
                    if (i >= tb.elems.size()) trap("out of bounds table access");
                    st.push_back(tb.elems[i].is_null ? 0 : (static_cast<uint64_t>(tb.elems[i].func) | (1ull << 32)));
                } else {
                    const uint64_t v = pop();
                    const uint32_t i = static_cast<uint32_t>(pop());
                    if (i >= tb.elems.size()) trap("out of bounds table access");
                    tb.elems[i] = (v >> 32) ? Ref{this, static_cast<uint32_t>(v), false, nullptr} : Ref{};
                }
                break;
            }
            case 0x28: { uint32_t v; std::memcpy(&v, addr(4), 4); st.push_back(v); break; }
            case 0x29: { uint64_t v; std::memcpy(&v, addr(8), 8); st.push_back(v); break; }
            case 0x2a: { uint32_t v; std::memcpy(&v, addr(4), 4); st.push_back(v); break; }
            case 0x2b: { uint64_t v; std::memcpy(&v, addr(8), 8); st.push_back(v); break; }
            case 0x2c: { int8_t v; std::memcpy(&v, addr(1), 1); st.push_back(u32bits(static_cast<uint32_t>(static_cast<int32_t>(v)))); break; }
            case 0x2d: { uint8_t v; std::memcpy(&v, addr(1), 1); st.push_back(v); break; }
            case 0x2e: { int16_t v; std::memcpy(&v, addr(2), 2); st.push_back(u32bits(static_cast<uint32_t>(static_cast<int32_t>(v)))); break; }
            case 0x2f: { uint16_t v; std::memcpy(&v, addr(2), 2); st.push_back(v); break; }
            case 0x30: { int8_t v; std::memcpy(&v, addr(1), 1); st.push_back(static_cast<uint64_t>(static_cast<int64_t>(v))); break; }
            case 0x31: { uint8_t v; std::memcpy(&v, addr(1), 1); st.push_back(v); break; }
            case 0x32: { int16_t v; std::memcpy(&v, addr(2), 2); st.push_back(static_cast<uint64_t>(static_cast<int64_t>(v))); break; }
            case 0x33: { uint16_t v; std::memcpy(&v, addr(2), 2); st.push_back(v); break; }
            case 0x34: { int32_t v; std::memcpy(&v, addr(4), 4); st.push_back(static_cast<uint64_t>(static_cast<int64_t>(v))); break; }
            case 0x35: { uint32_t v; std::memcpy(&v, addr(4), 4); st.push_back(v); break; }
            case 0x36: case 0x38: { uint64_t v; uint8_t* p = storeAddr(4, v); const uint32_t x = static_cast<uint32_t>(v); std::memcpy(p, &x, 4); break; }
            case 0x37: case 0x39: { uint64_t v; uint8_t* p = storeAddr(8, v); std::memcpy(p, &v, 8); break; }
            case 0x3a: case 0x3c: { uint64_t v; uint8_t* p = storeAddr(1, v); const uint8_t x = static_cast<uint8_t>(v); std::memcpy(p, &x, 1); break; }
            case 0x3b: case 0x3d: { uint64_t v; uint8_t* p = storeAddr(2, v); const uint16_t x = static_cast<uint16_t>(v); std::memcpy(p, &x, 2); break; }
            case 0x3e: { uint64_t v; uint8_t* p = storeAddr(4, v); const uint32_t x = static_cast<uint32_t>(v); std::memcpy(p, &x, 4); break; }
            case 0x3f: byteAt(); if (!mem) trap("unknown memory"); st.push_back(u32bits(static_cast<uint32_t>(mem->pages()))); break;
            case 0x40: {
                byteAt();
                if (!mem) trap("unknown memory");
                const int64_t old = mem->grow(static_cast<uint32_t>(pop()));
                st.push_back(u32bits(static_cast<uint32_t>(static_cast<int32_t>(old))));
                break;
            }
            case 0x41: st.push_back(u32bits(static_cast<uint32_t>(sleb(32)))); break;
            case 0x42: st.push_back(static_cast<uint64_t>(sleb(64))); break;
            case 0x43: { if (pc + 4 > size) trap("unexpected end"); uint32_t v; std::memcpy(&v, base + pc, 4); pc += 4; st.push_back(v); break; }
            case 0x44: { if (pc + 8 > size) trap("unexpected end"); uint64_t v; std::memcpy(&v, base + pc, 8); pc += 8; st.push_back(v); break; }

            case 0x45: st.push_back(static_cast<uint32_t>(pop()) == 0 ? 1 : 0); break;
            case 0x46: BIN_I32(a == b ? 1u : 0u)
            case 0x47: BIN_I32(a != b ? 1u : 0u)
            case 0x48: BIN_I32(static_cast<int32_t>(a) < static_cast<int32_t>(b) ? 1u : 0u)
            case 0x49: BIN_I32(a < b ? 1u : 0u)
            case 0x4a: BIN_I32(static_cast<int32_t>(a) > static_cast<int32_t>(b) ? 1u : 0u)
            case 0x4b: BIN_I32(a > b ? 1u : 0u)
            case 0x4c: BIN_I32(static_cast<int32_t>(a) <= static_cast<int32_t>(b) ? 1u : 0u)
            case 0x4d: BIN_I32(a <= b ? 1u : 0u)
            case 0x4e: BIN_I32(static_cast<int32_t>(a) >= static_cast<int32_t>(b) ? 1u : 0u)
            case 0x4f: BIN_I32(a >= b ? 1u : 0u)
            case 0x50: st.push_back(pop() == 0 ? 1 : 0); break;
            case 0x51: CMP_I64(a == b)
            case 0x52: CMP_I64(a != b)
            case 0x53: CMP_I64(static_cast<int64_t>(a) < static_cast<int64_t>(b))
            case 0x54: CMP_I64(a < b)
            case 0x55: CMP_I64(static_cast<int64_t>(a) > static_cast<int64_t>(b))
            case 0x56: CMP_I64(a > b)
            case 0x57: CMP_I64(static_cast<int64_t>(a) <= static_cast<int64_t>(b))
            case 0x58: CMP_I64(a <= b)
            case 0x59: CMP_I64(static_cast<int64_t>(a) >= static_cast<int64_t>(b))
            case 0x5a: CMP_I64(a >= b)
            case 0x5b: CMP_F32(a == b)
            case 0x5c: CMP_F32(a != b)
            case 0x5d: CMP_F32(a < b)
            case 0x5e: CMP_F32(a > b)
            case 0x5f: CMP_F32(a <= b)
            case 0x60: CMP_F32(a >= b)
            case 0x61: CMP_F64(a == b)
            case 0x62: CMP_F64(a != b)
            case 0x63: CMP_F64(a < b)
            case 0x64: CMP_F64(a > b)
            case 0x65: CMP_F64(a <= b)
            case 0x66: CMP_F64(a >= b)

            case 0x67: { const uint32_t a = static_cast<uint32_t>(pop()); st.push_back(static_cast<uint32_t>(std::countl_zero(a))); break; }
            case 0x68: { const uint32_t a = static_cast<uint32_t>(pop()); st.push_back(static_cast<uint32_t>(std::countr_zero(a))); break; }
            case 0x69: { const uint32_t a = static_cast<uint32_t>(pop()); st.push_back(static_cast<uint32_t>(std::popcount(a))); break; }
            case 0x6a: BIN_I32(a + b)
            case 0x6b: BIN_I32(a - b)
            case 0x6c: BIN_I32(a * b)
            case 0x6d: {
                const int32_t b = static_cast<int32_t>(pop()), a = static_cast<int32_t>(pop());
                if (b == 0) trap("integer divide by zero");
                if (a == std::numeric_limits<int32_t>::min() && b == -1) trap("integer overflow");
                st.push_back(u32bits(static_cast<uint32_t>(a / b)));
                break;
            }
            case 0x6e: { const uint32_t b = static_cast<uint32_t>(pop()), a = static_cast<uint32_t>(pop()); if (!b) trap("integer divide by zero"); st.push_back(a / b); break; }
            case 0x6f: {
                const int32_t b = static_cast<int32_t>(pop()), a = static_cast<int32_t>(pop());
                if (b == 0) trap("integer divide by zero");
                st.push_back(u32bits(b == -1 ? 0u : static_cast<uint32_t>(a % b)));
                break;
            }
            case 0x70: { const uint32_t b = static_cast<uint32_t>(pop()), a = static_cast<uint32_t>(pop()); if (!b) trap("integer divide by zero"); st.push_back(a % b); break; }
            case 0x71: BIN_I32(a & b)
            case 0x72: BIN_I32(a | b)
            case 0x73: BIN_I32(a ^ b)
            case 0x74: BIN_I32(a << (b & 31))
            case 0x75: BIN_I32(static_cast<uint32_t>(static_cast<int32_t>(a) >> (b & 31)))
            case 0x76: BIN_I32(a >> (b & 31))
            case 0x77: BIN_I32(std::rotl(a, static_cast<int>(b & 31)))
            case 0x78: BIN_I32(std::rotr(a, static_cast<int>(b & 31)))

            case 0x79: { const uint64_t a = pop(); st.push_back(static_cast<uint64_t>(std::countl_zero(a))); break; }
            case 0x7a: { const uint64_t a = pop(); st.push_back(static_cast<uint64_t>(std::countr_zero(a))); break; }
            case 0x7b: { const uint64_t a = pop(); st.push_back(static_cast<uint64_t>(std::popcount(a))); break; }
            case 0x7c: BIN_I64(a + b)
            case 0x7d: BIN_I64(a - b)
            case 0x7e: BIN_I64(a * b)
            case 0x7f: {
                const int64_t b = static_cast<int64_t>(pop()), a = static_cast<int64_t>(pop());
                if (b == 0) trap("integer divide by zero");
                if (a == std::numeric_limits<int64_t>::min() && b == -1) trap("integer overflow");
                st.push_back(static_cast<uint64_t>(a / b));
                break;
            }
            case 0x80: { const uint64_t b = pop(), a = pop(); if (!b) trap("integer divide by zero"); st.push_back(a / b); break; }
            case 0x81: {
                const int64_t b = static_cast<int64_t>(pop()), a = static_cast<int64_t>(pop());
                if (b == 0) trap("integer divide by zero");
                st.push_back(b == -1 ? 0 : static_cast<uint64_t>(a % b));
                break;
            }
            case 0x82: { const uint64_t b = pop(), a = pop(); if (!b) trap("integer divide by zero"); st.push_back(a % b); break; }
            case 0x83: BIN_I64(a & b)
            case 0x84: BIN_I64(a | b)
            case 0x85: BIN_I64(a ^ b)
            case 0x86: BIN_I64(a << (b & 63))
            case 0x87: BIN_I64(static_cast<uint64_t>(static_cast<int64_t>(a) >> (b & 63)))
            case 0x88: BIN_I64(a >> (b & 63))
            case 0x89: BIN_I64(std::rotl(a, static_cast<int>(b & 63)))
            case 0x8a: BIN_I64(std::rotr(a, static_cast<int>(b & 63)))

            case 0x8b: UN_F32(std::fabs(a))
            case 0x8c: UN_F32(-a)
            case 0x8d: UN_F32(std::ceil(a))
            case 0x8e: UN_F32(std::floor(a))
            case 0x8f: UN_F32(std::trunc(a))
            case 0x90: UN_F32(nearest(a))
            case 0x91: UN_F32(std::sqrt(a))
            case 0x92: BIN_F32(a + b)
            case 0x93: BIN_F32(a - b)
            case 0x94: BIN_F32(a * b)
            case 0x95: BIN_F32(a / b)
            case 0x96: BIN_F32(wasmMin(a, b))
            case 0x97: BIN_F32(wasmMax(a, b))
            case 0x98: BIN_F32(std::copysign(a, b))
            case 0x99: UN_F64(std::fabs(a))
            case 0x9a: UN_F64(-a)
            case 0x9b: UN_F64(std::ceil(a))
            case 0x9c: UN_F64(std::floor(a))
            case 0x9d: UN_F64(std::trunc(a))
            case 0x9e: UN_F64(nearest(a))
            case 0x9f: UN_F64(std::sqrt(a))
            case 0xa0: BIN_F64(a + b)
            case 0xa1: BIN_F64(a - b)
            case 0xa2: BIN_F64(a * b)
            case 0xa3: BIN_F64(a / b)
            case 0xa4: BIN_F64(wasmMin(a, b))
            case 0xa5: BIN_F64(wasmMax(a, b))
            case 0xa6: BIN_F64(std::copysign(a, b))

            case 0xa7: st.push_back(static_cast<uint32_t>(pop())); break;
            case 0xa8: st.push_back(u32bits(static_cast<uint32_t>(truncChecked<int32_t>(bitsTo<float>(pop()))))); break;
            case 0xa9: st.push_back(truncChecked<uint32_t>(bitsTo<float>(pop()))); break;
            case 0xaa: st.push_back(u32bits(static_cast<uint32_t>(truncChecked<int32_t>(bitsTo<double>(pop()))))); break;
            case 0xab: st.push_back(truncChecked<uint32_t>(bitsTo<double>(pop()))); break;
            case 0xac: st.push_back(static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(pop())))); break;
            case 0xad: st.push_back(static_cast<uint32_t>(pop())); break;
            case 0xae: st.push_back(static_cast<uint64_t>(truncChecked<int64_t>(bitsTo<float>(pop())))); break;
            case 0xaf: st.push_back(truncChecked<uint64_t>(bitsTo<float>(pop()))); break;
            case 0xb0: st.push_back(static_cast<uint64_t>(truncChecked<int64_t>(bitsTo<double>(pop())))); break;
            case 0xb1: st.push_back(truncChecked<uint64_t>(bitsTo<double>(pop()))); break;
            case 0xb2: st.push_back(fbits(static_cast<float>(static_cast<int32_t>(pop())))); break;
            case 0xb3: st.push_back(fbits(static_cast<float>(static_cast<uint32_t>(pop())))); break;
            case 0xb4: st.push_back(fbits(static_cast<float>(static_cast<int64_t>(pop())))); break;
            case 0xb5: st.push_back(fbits(static_cast<float>(pop()))); break;
            case 0xb6: st.push_back(fbits(static_cast<float>(bitsTo<double>(pop())))); break;
            case 0xb7: st.push_back(dbits(static_cast<double>(static_cast<int32_t>(pop())))); break;
            case 0xb8: st.push_back(dbits(static_cast<double>(static_cast<uint32_t>(pop())))); break;
            case 0xb9: st.push_back(dbits(static_cast<double>(static_cast<int64_t>(pop())))); break;
            case 0xba: st.push_back(dbits(static_cast<double>(pop()))); break;
            case 0xbb: st.push_back(dbits(static_cast<double>(bitsTo<float>(pop())))); break;
            case 0xbc: case 0xbe: st.push_back(static_cast<uint32_t>(pop())); break;   // reinterpretations: the bits as they are
            case 0xbd: case 0xbf: break;
            case 0xc0: st.push_back(u32bits(static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(pop()))))); break;
            case 0xc1: st.push_back(u32bits(static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(pop()))))); break;
            case 0xc2: st.push_back(static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(pop())))); break;
            case 0xc3: st.push_back(static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(pop())))); break;
            case 0xc4: st.push_back(static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(pop())))); break;

            case 0xd0: byteAt(); st.push_back(0); break;
            case 0xd1: st.push_back(pop() == 0 ? 1 : 0); break;
            case 0xd2: st.push_back(static_cast<uint64_t>(uleb()) | (1ull << 32)); break;

            case 0xfc00: st.push_back(u32bits(static_cast<uint32_t>(truncSat<int32_t>(bitsTo<float>(pop()))))); break;
            case 0xfc01: st.push_back(truncSat<uint32_t>(bitsTo<float>(pop()))); break;
            case 0xfc02: st.push_back(u32bits(static_cast<uint32_t>(truncSat<int32_t>(bitsTo<double>(pop()))))); break;
            case 0xfc03: st.push_back(truncSat<uint32_t>(bitsTo<double>(pop()))); break;
            case 0xfc04: st.push_back(static_cast<uint64_t>(truncSat<int64_t>(bitsTo<float>(pop())))); break;
            case 0xfc05: st.push_back(truncSat<uint64_t>(bitsTo<float>(pop()))); break;
            case 0xfc06: st.push_back(static_cast<uint64_t>(truncSat<int64_t>(bitsTo<double>(pop())))); break;
            case 0xfc07: st.push_back(truncSat<uint64_t>(bitsTo<double>(pop()))); break;
            case 0xfc08: {   // memory.init
                const uint32_t seg = uleb();
                byteAt();
                const uint64_t n = static_cast<uint32_t>(pop()), s = static_cast<uint32_t>(pop()), d = static_cast<uint32_t>(pop());
                if (!mem || seg >= module->datas.size()) trap("unknown data segment");
                const DataSegment& ds = module->datas[seg];
                const uint64_t have = dropped_datas[seg] ? 0 : ds.size;
                auto& bytes = mem->data->bytes;
                if (s + n > have || d + n > bytes.size()) trap("memory access out of bounds");
                if (n) std::memcpy(bytes.data() + d, module->bytes.data() + ds.start + s, n);
                break;
            }
            case 0xfc09: { const uint32_t seg = uleb(); if (seg < dropped_datas.size()) dropped_datas[seg] = true; break; }
            case 0xfc0a: {   // memory.copy
                byteAt(); byteAt();
                const uint64_t n = static_cast<uint32_t>(pop()), s = static_cast<uint32_t>(pop()), d = static_cast<uint32_t>(pop());
                if (!mem) trap("unknown memory");
                auto& bytes = mem->data->bytes;
                if (s + n > bytes.size() || d + n > bytes.size()) trap("memory access out of bounds");
                if (n) std::memmove(bytes.data() + d, bytes.data() + s, n);
                break;
            }
            case 0xfc0b: {   // memory.fill
                byteAt();
                const uint64_t n = static_cast<uint32_t>(pop());
                const uint8_t v = static_cast<uint8_t>(pop());
                const uint64_t d = static_cast<uint32_t>(pop());
                if (!mem) trap("unknown memory");
                auto& bytes = mem->data->bytes;
                if (d + n > bytes.size()) trap("memory access out of bounds");
                if (n) std::memset(bytes.data() + d, v, n);
                break;
            }
            case 0xfc0c: {   // table.init
                const uint32_t seg = uleb(), t = uleb();
                const uint64_t n = static_cast<uint32_t>(pop()), s = static_cast<uint32_t>(pop()), d = static_cast<uint32_t>(pop());
                if (seg >= module->elems.size() || t >= tables.size()) trap("unknown element segment");
                const ElemSegment& es = module->elems[seg];
                const uint64_t have = dropped_elems[seg] ? 0 : es.items.size();
                Table& tb = *tables[t];
                if (s + n > have || d + n > tb.elems.size()) trap("out of bounds table access");
                for (uint64_t k = 0; k < n; ++k) {
                    Ref ref;
                    evalConst(es.items[s + k], &ref);
                    (void)0;   // (its own functions: the table's holder keeps this instance)
                    tb.elems[d + k] = std::move(ref);
                }
                break;
            }
            case 0xfc0d: { const uint32_t seg = uleb(); if (seg < dropped_elems.size()) dropped_elems[seg] = true; break; }
            case 0xfc0e: {   // table.copy
                const uint32_t dt = uleb(), sti = uleb();
                const uint64_t n = static_cast<uint32_t>(pop()), s = static_cast<uint32_t>(pop()), d = static_cast<uint32_t>(pop());
                if (dt >= tables.size() || sti >= tables.size()) trap("unknown table");
                Table& to = *tables[dt];
                Table& from = *tables[sti];
                if (s + n > from.elems.size() || d + n > to.elems.size()) trap("out of bounds table access");
                std::vector<Ref> part(from.elems.begin() + static_cast<ptrdiff_t>(s), from.elems.begin() + static_cast<ptrdiff_t>(s + n));
                std::copy(part.begin(), part.end(), to.elems.begin() + static_cast<ptrdiff_t>(d));
                break;
            }
            case 0xfc0f: {   // table.grow
                const uint32_t t = uleb();
                const uint64_t n = static_cast<uint32_t>(pop());
                const uint64_t v = pop();
                if (t >= tables.size()) trap("unknown table");
                Table& tb = *tables[t];
                const uint64_t old = tb.elems.size();
                if (old + n > tb.max.value_or(10'000'000) || old + n > 10'000'000) {
                    st.push_back(u32bits(0xffffffffu));
                } else {
                    tb.elems.resize(old + n, (v >> 32) ? Ref{this, static_cast<uint32_t>(v), false, nullptr} : Ref{});
                    st.push_back(u32bits(static_cast<uint32_t>(old)));
                }
                break;
            }
            case 0xfc10: { const uint32_t t = uleb(); if (t >= tables.size()) trap("unknown table"); st.push_back(u32bits(static_cast<uint32_t>(tables[t]->elems.size()))); break; }
            case 0xfc11: {   // table.fill
                const uint32_t t = uleb();
                const uint64_t n = static_cast<uint32_t>(pop());
                const uint64_t v = pop();
                const uint64_t d = static_cast<uint32_t>(pop());
                if (t >= tables.size()) trap("unknown table");
                Table& tb = *tables[t];
                if (d + n > tb.elems.size()) trap("out of bounds table access");
                for (uint64_t k = 0; k < n; ++k) tb.elems[d + k] = (v >> 32) ? Ref{this, static_cast<uint32_t>(v), false, nullptr} : Ref{};
                break;
            }
            default: trap("unknown instruction");
        }
    }
#undef BIN_I32
#undef BIN_I64
#undef CMP_I64
#undef BIN_F32
#undef BIN_F64
#undef CMP_F32
#undef CMP_F64
#undef UN_F32
#undef UN_F64

    // What it returns: the top of the stack, as many as its type says.
    const size_t n = type.results.size();
    if (st.size() < n) trap("value stack underflow");
    return std::vector<uint64_t>(st.end() - static_cast<ptrdiff_t>(n), st.end());
}

}  // namespace fbx::xweb::js::wasm
