// The baseline JIT (jit.h): x86-64 machine code for the VM's fast paths.

#include "jit.h"

#include <sys/mman.h>

#include <algorithm>
#include <bit>
#include <limits>
#include <optional>
#include <span>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <cstring>

#include "ast.h"
#include "vm_ops.h"
#include "xweb/js.h"

namespace fbx::xweb::js::jit {

bool enabled() {
#if defined(__x86_64__)
    static const bool on = std::getenv("XWEB_NO_JIT") == nullptr;
    return on;
#else
    return false;
#endif
}

bool eager() {
    static const bool on = std::getenv("XWEB_JIT_EAGER") != nullptr;
    return on;
}

namespace {
struct ExitCounts {
    uint64_t n[512] = {};
    uint64_t inlined = 0;   // calls compiled in place
    ~ExitCounts() {
        if (inlined) std::fprintf(stderr, "[jit] calls compiled in place: %llu\n", static_cast<unsigned long long>(inlined));
        std::vector<std::pair<uint64_t, uint32_t>> v;
        for (uint32_t i = 0; i < 512; ++i)
            if (n[i]) v.emplace_back(n[i], i);
        std::sort(v.rbegin(), v.rend());
        for (size_t i = 0; i < v.size() && i < 20; ++i) std::fprintf(stderr, "[jit] %s op %u: %llu\n", v[i].second >= 256 ? "came in at" : "stopped at", v[i].second & 255, static_cast<unsigned long long>(v[i].first));
    }
};
ExitCounts& exitCounts() {
    static ExitCounts c;
    return c;
}
}  // namespace

bool stats() {
    static const bool on = std::getenv("XWEB_JIT_STATS") != nullptr;
    return on;
}

void noteExit(uint32_t op) { ++exitCounts().n[op & 511]; }
void noteInlined() { ++exitCounts().inlined; }

Code::~Code() {
    if (mem_) munmap(mem_, size_);
}

// (Not checked by UBSan's -fsanitize=function: it reads a signature in the 8 bytes before
// the function called, and the machine code starts its own mapping, after which the page
// before may be no one's: a SEGV under the sanitizers, as layout had it.)
#if defined(__clang__)
[[clang::no_sanitize("function")]]
#endif
uint32_t Code::run(Frame& f, uint32_t pc) const {
    using Fn = uint32_t (*)(Frame*, const void*);
    const Fn fn = reinterpret_cast<Fn>(mem_);
    return fn(&f, static_cast<const char*>(mem_) + entry_[pc]);
}

#if defined(__x86_64__)

namespace {

// Values' bits (js.h): numbers are doubles below kTagBase; strings and BigInts (counted,
// a reference held) from kCounted up.
constexpr uint64_t kTagBase = 0xFFF8ull << 48;
constexpr uint64_t kCounted = 0xFFFEull << 48;
constexpr uint32_t kTagObject = 0xFFFC, kTagString = 0xFFFE;
constexpr uint64_t kUndefined = 0xFFF8ull << 48, kNull = 0xFFF9ull << 48, kFalse = 0xFFFAull << 48, kTrue = kFalse | 1,
                   kEmpty = 0xFFFBull << 48;
constexpr uint64_t kNaN = 0x7FF8000000000000ull;

// A register about to be written that holds a string: let go of it (undefined there
// now). Called from the machine code; it can't throw.
void releaseRegister(Value* v) noexcept { *v = Value::undefined(); }
// A direct call's registers, all let go of.
void releaseRegisters(Value* v, uint64_t n) noexcept {
    for (uint64_t i = 0; i < n; ++i) v[i] = Value::undefined();
}

uint64_t doubleBits(double d) {
    uint64_t b;
    std::memcpy(&b, &d, sizeof b);
    return b;
}

enum Reg : int { RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7, R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15 };
enum Cc : int { O = 0, B = 2, AE = 3, E = 4, NE = 5, BE = 6, A = 7, S = 8, P = 0xA, NP = 0xB, L = 0xC, GE = 0xD, LE = 0xE, G = 0xF };
constexpr int XMM0 = 0, XMM1 = 1;

// Frame's fields (jit.h).
constexpr int32_t kFrameR = 0, kFrameSteps = 8, kFrameBudget = 16, kFrameSite = 24, kFrameFuel = 28, kFrameCtx = 32, kFrameClosure = 40, kFramePlaces = 48,
                  kFrameStringProto = 56, kFrameCharCodeAt = 64;
static_assert(offsetof(Frame, fuel) == kFrameFuel && offsetof(Frame, ctx) == kFrameCtx && offsetof(Frame, site) == kFrameSite &&
              offsetof(Frame, closure) == kFrameClosure && offsetof(Frame, places) == kFramePlaces &&
              offsetof(Frame, string_proto) == kFrameStringProto && offsetof(Frame, char_code_at) == kFrameCharCodeAt);

struct Asm {
    std::vector<uint8_t> b;

    size_t pos() const { return b.size(); }
    void u8(uint8_t x) { b.push_back(x); }
    void u32(uint32_t x) {
        for (int i = 0; i < 4; ++i) u8(static_cast<uint8_t>(x >> (8 * i)));
    }
    void u64(uint64_t x) {
        for (int i = 0; i < 8; ++i) u8(static_cast<uint8_t>(x >> (8 * i)));
    }
    void patch32(size_t at, uint32_t x) {
        for (int i = 0; i < 4; ++i) b[at + i] = static_cast<uint8_t>(x >> (8 * i));
    }
    void rex(bool w, int reg, int rm) {
        const uint8_t r = static_cast<uint8_t>(0x40 | (w ? 8 : 0) | ((reg >> 3) << 2) | (rm >> 3));
        if (r != 0x40) u8(r);
    }
    void modrr(int reg, int rm) { u8(static_cast<uint8_t>(0xC0 | ((reg & 7) << 3) | (rm & 7))); }
    // [base + disp32]
    void mem(int reg, int base, int32_t disp) {
        u8(static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | (base & 7)));
        if ((base & 7) == RSP) u8(0x24);
        u32(static_cast<uint32_t>(disp));
    }

    void load(int dst, int base, int32_t disp) { rex(true, dst, base); u8(0x8B); mem(dst, base, disp); }
    void store(int base, int32_t disp, int src) { rex(true, src, base); u8(0x89); mem(src, base, disp); }
    void store32(int base, int32_t disp, int src) { rex(false, src, base); u8(0x89); mem(src, base, disp); }
    void storeImm32(int base, int32_t disp, uint32_t imm) { rex(false, 0, base); u8(0xC7); mem(0, base, disp); u32(imm); }
    void movImm(int dst, uint64_t imm) {
        u8(static_cast<uint8_t>(0x48 | (dst >> 3)));
        u8(static_cast<uint8_t>(0xB8 + (dst & 7)));
        u64(imm);
    }
    void mov(int dst, int src) { rex(true, src, dst); u8(0x89); modrr(src, dst); }
    void mov32(int dst, int src) { rex(false, src, dst); u8(0x89); modrr(src, dst); }
    void xor64(int dst, int src) { rex(true, src, dst); u8(0x31); modrr(src, dst); }
    void cmp(int a, int b2) { rex(true, b2, a); u8(0x39); modrr(b2, a); }   // flags of a - b
    void cmpMem(int a, int base, int32_t disp) { rex(true, a, base); u8(0x3B); mem(a, base, disp); }
    void addImm8(int r, int8_t imm) { rex(true, 0, r); u8(0x83); modrr(0, r); u8(static_cast<uint8_t>(imm)); }
    void addImm32(int r, int32_t imm) { rex(true, 0, r); u8(0x81); modrr(0, r); u32(static_cast<uint32_t>(imm)); }
    void test64(int a, int b2) { rex(true, b2, a); u8(0x85); modrr(b2, a); }
    void load32(int dst, int base, int32_t disp) { rex(false, dst, base); u8(0x8B); mem(dst, base, disp); }
    void add64(int dst, int src) { rex(true, src, dst); u8(0x01); modrr(src, dst); }
    void alu64Or(int dst, int src) { rex(true, src, dst); u8(0x09); modrr(src, dst); }
    void testByte(int base, int32_t disp, uint8_t imm) { rex(false, 0, base); u8(0xF6); mem(0, base, disp); u8(imm); }
    void testImm32(int r, uint32_t imm) { rex(false, 0, r); u8(0xF7); modrr(0, r); u32(imm); }
    void subMem32Imm8(int base, int32_t disp, int8_t imm) { rex(false, 0, base); u8(0x83); mem(5, base, disp); u8(static_cast<uint8_t>(imm)); }
    void addMem32Imm8(int base, int32_t disp, int8_t imm) { rex(false, 0, base); u8(0x83); mem(0, base, disp); u8(static_cast<uint8_t>(imm)); }
    void cmpMem32Imm8(int base, int32_t disp, int8_t imm) { rex(false, 0, base); u8(0x83); mem(7, base, disp); u8(static_cast<uint8_t>(imm)); }
    // The 16 bits at [base + index * 2] (none of them past rdi)
    void load16At(int dst, int base, int index) { u8(0x0F); u8(0xB7); u8(static_cast<uint8_t>(0x04 | (dst << 3))); u8(static_cast<uint8_t>(0x40 | (index << 3) | base)); }
    void cmpByte(int base, int32_t disp, uint8_t imm) { rex(false, 0, base); u8(0x80); mem(7, base, disp); u8(imm); }
    void cmp32Imm(int r, uint32_t imm) { rex(false, 0, r); u8(0x81); modrr(7, r); u32(imm); }
    void cmp64Imm(int r, int32_t imm) { rex(true, 0, r); u8(0x81); modrr(7, r); u32(static_cast<uint32_t>(imm)); }
    void sub64(int dst, int src) { rex(true, src, dst); u8(0x29); modrr(src, dst); }
    // shl 4, shr 5 of all 64 bits, by an immediate
    void shift64Imm(int ext, int r, uint8_t n) { rex(true, 0, r); u8(0xC1); modrr(ext, r); u8(n); }
    // [base + index * 8] (none of them past rdi)
    void loadAt(int dst, int base, int index) { u8(0x48); u8(0x8B); u8(static_cast<uint8_t>(0x04 | (dst << 3))); u8(static_cast<uint8_t>(0xC0 | (index << 3) | base)); }
    void storeAt(int base, int index, int src) { u8(0x48); u8(0x89); u8(static_cast<uint8_t>(0x04 | (src << 3))); u8(static_cast<uint8_t>(0xC0 | (index << 3) | base)); }
    // 32-bit and/or/xor dst, src
    void alu32(uint8_t op, int dst, int src) { rex(false, src, dst); u8(op); modrr(src, dst); }
    // and 4, or 1, xor 6: dst op= imm
    void alu32Imm(int ext, int dst, uint32_t imm) { rex(false, 0, dst); u8(0x81); modrr(ext, dst); u32(imm); }
    // shl 4, shr 5, sar 7: by cl, or by an immediate
    void shiftCl(int ext, int r) { rex(false, 0, r); u8(0xD3); modrr(ext, r); }
    void shiftImm(int ext, int r, uint8_t n) { rex(false, 0, r); u8(0xC1); modrr(ext, r); u8(n); }
    void setcc(int cc, int r8) { rex(false, 0, r8); u8(0x0F); u8(static_cast<uint8_t>(0x90 + cc)); modrr(0, r8); }
    void andByte(int dst, int src) { u8(0x20); modrr(src, dst); }   // al, cl only
    void orByte(int dst, int src) { u8(0x08); modrr(src, dst); }
    void push(int r) { if (r >= 8) u8(0x41); u8(static_cast<uint8_t>(0x50 + (r & 7))); }
    void pop(int r) { if (r >= 8) u8(0x41); u8(static_cast<uint8_t>(0x58 + (r & 7))); }
    void testAl() { u8(0x84); u8(0xC0); }
    void callReg(int r) { rex(false, 0, r); u8(0xFF); modrr(2, r); }
    void lea(int dst, int base, int32_t disp) { rex(true, dst, base); u8(0x8D); mem(dst, base, disp); }
    void jmpReg(int r) { rex(false, 0, r); u8(0xFF); modrr(4, r); }
    void ret() { u8(0xC3); }
    void movImm32(int r, uint32_t imm) { if (r >= 8) u8(0x41); u8(static_cast<uint8_t>(0xB8 + (r & 7))); u32(imm); }

    // xmm <-> general registers, scalar double arithmetic
    void movqToX(int x, int r) { u8(0x66); rex(true, x, r); u8(0x0F); u8(0x6E); modrr(x, r); }
    void movqFromX(int r, int x) { u8(0x66); rex(true, x, r); u8(0x0F); u8(0x7E); modrr(x, r); }
    void sd(uint8_t op, int dst, int src) { u8(0xF2); u8(0x0F); u8(op); modrr(dst, src); }   // add 58, mul 59, sub 5C, div 5E
    void ucomisd(int a, int b2) { u8(0x66); u8(0x0F); u8(0x2E); modrr(a, b2); }
    void xorpd(int a, int b2) { u8(0x66); u8(0x0F); u8(0x57); modrr(a, b2); }
    void cvttsd2si64(int r, int x) { u8(0xF2); rex(true, r, x); u8(0x0F); u8(0x2C); modrr(r, x); }
    void cvtsi2sd32(int x, int r) { u8(0xF2); rex(false, x, r); u8(0x0F); u8(0x2A); modrr(x, r); }
    void cvtsi2sd64(int x, int r) { u8(0xF2); rex(true, x, r); u8(0x0F); u8(0x2A); modrr(x, r); }

    void movapd(int dst, int src) { if (dst == src) return; u8(0x66); u8(0x0F); u8(0x28); modrr(dst, src); }
    void loadX(int x, int base, int32_t disp) { u8(0xF2); rex(false, x, base); u8(0x0F); u8(0x10); mem(x, base, disp); }
    void storeX(int base, int32_t disp, int x) { u8(0xF2); rex(false, x, base); u8(0x0F); u8(0x11); mem(x, base, disp); }
    void movsxd(int dst, int src) { rex(true, dst, src); u8(0x63); modrr(dst, src); }

    // Jumps, their rel32 patched later: where the operand is.
    size_t jcc(int cc) { u8(0x0F); u8(static_cast<uint8_t>(0x80 + cc)); u32(0); return pos() - 4; }
    size_t jmp() { u8(0xE9); u32(0); return pos() - 4; }
    void bind(size_t operand, size_t to) { patch32(operand, static_cast<uint32_t>(static_cast<int64_t>(to) - static_cast<int64_t>(operand + 4))); }
};

class Compiler {
public:
    Compiler(const std::vector<uint32_t>& ops, const std::vector<uint32_t>& starts, const std::vector<uint64_t>& consts, const Helpers& helpers,
             const Layout& layout, const Place* places, const std::vector<uint32_t>& avoid, const std::vector<Inline>& inlines, const Caches& caches)
        : ops_(ops), starts_(starts), consts_(consts), helpers_(helpers), layout_(layout), places_(places), caches_(caches),
          a_(own_) {
        // (By instruction: arrays, not hash tables, which cost more than the rest of a
        // compile of a big function, and some are compiled several times.)
        avoid_.assign(ops.size() + 1, 0);
        for (const uint32_t pc : avoid) if (pc < avoid_.size()) avoid_[pc] = 1;
        if (!inlines.empty()) {
            inlines_.assign(ops.size() + 1, nullptr);
            for (const Inline& in : inlines) if (in.pc < inlines_.size()) inlines_[in.pc] = &in;
        }
    }
    // A callee's, done in place (inlineCall): into the caller's code.
    // Its registers (rbx) are followed by its closure and its `this` (an object).
    Compiler(const Inline& in, const Helpers& helpers, const Layout& layout, Asm& into)
        : ops_(*in.ops), starts_(*in.starts), consts_(in.consts), helpers_(helpers), layout_(layout), places_(in.places), caches_(in.caches),
          a_(into), in_place_(&in) {}

    // The callee's instructions (rbx its registers): where they stop to `bail`, their
    // returns (rax the value) to `back`. False: something here it can't do in place.
    bool body(std::vector<size_t>& bail, std::vector<size_t>& back) {
        std::vector<int32_t> at(ops_.size() + 1, -1);
        findLeaders();
        bool wrote = false;   // a property's been set: from here on nothing may stop (the call would set it again)
        for (const uint32_t pc : starts_) {
            index_ = static_cast<uint32_t>(&pc - starts_.data());
            at[pc] = static_cast<int32_t>(a_.pos());
            arrive(pc);
            const uint32_t* o = ops_.data() + pc;
            switch (static_cast<Opc>(o[0])) {
                case OpSite: continue;   // (it can't throw, nor run long: no statement's place kept, no step counted)
                case OpReturn:
                    // (A string returned is the call's to make, all of it again: not after a set.)
                    if (wrote && !isPlain(o[1])) return false;
                    a_.load(RAX, RBX, reg(o[1]));
                    back.push_back(a_.jmp());
                    continue;
                case OpReturnUndef:
                    a_.movImm(RAX, kUndefined);
                    back.push_back(a_.jmp());
                    continue;
                case OpLoop: return false;
                default: break;
            }
            exits_here_.clear();
            releases_here_.clear();
            const size_t jumps_before = jumps_.size();
            if (!op(pc)) return false;
            if (!keeps_) known_.clear();
            if (wrote && !(exits_here_.empty() && releases_here_.empty())) return false;
            if (o[0] == OpSetNamed) wrote = true;
            for (size_t j = jumps_before; j < jumps_.size(); ++j)
                if (jumps_[j].second <= pc) return false;   // (no loops)
            bail.insert(bail.end(), exits_here_.begin(), exits_here_.end());
            // A string it has in a register isn't one it holds (the caller's argument, not
            // counted again): never let go of here.
            for (const auto& [j, d] : releases_here_) bail.push_back(j);
        }
        a_.movImm(RAX, kUndefined);   // (off the end: never, as compiled)
        back.push_back(a_.jmp());
        for (const auto& [operand, target] : jumps_) {
            if (target >= at.size() || at[target] < 0 || known_at_[target]) return false;
            a_.bind(operand, static_cast<size_t>(at[target]));
        }
        return true;
    }

    bool run(std::vector<uint8_t>& out, std::vector<int32_t>& entry, std::vector<uint8_t>& is_fast, bool& whole) {
        whole = true;
        entry.assign(ops_.size(), -1);
        is_fast.assign(ops_.size(), 0);
        std::vector<int32_t> at(ops_.size(), -1);   // every instruction's code (an exit at least)
        // Entry: (Frame* rdi, code rsi). rbx the registers, r12 the frame, r13 and r14 the
        // number and counted boundaries.
        a_.push(RBX);
        a_.push(R12);
        a_.push(R13);
        a_.push(R14);
        a_.push(R15);
        a_.push(RBP);
        a_.load(RBX, RDI, kFrameR);
        a_.mov(R12, RDI);
        a_.movImm(R13, kTagBase);
        a_.movImm(R14, kCounted);
        a_.jmpReg(RSI);
        epilogue_ = a_.pos();
        a_.pop(RBP);
        a_.pop(R15);
        a_.pop(R14);
        a_.pop(R13);
        a_.pop(R12);
        a_.pop(RBX);
        a_.ret();

        size_t fast = 0;
        std::vector<uint32_t> fast_at;
        succ_from_.assign(ops_.size() + 1, 0);
        succ_to_.assign(ops_.size() + 1, 0);
        findLeaders();
        findFacts();
        std::vector<int32_t> before_loop;   // a loop's start: where it's come into from before it, what's guessed checked
        std::vector<std::pair<size_t, uint32_t>> wrong;
        if (facts_known_) before_loop.assign(ops_.size() + 1, -1);
        for (size_t i = 0; i < starts_.size(); ++i) {
            const uint32_t pc = starts_[i];
            index_ = static_cast<uint32_t>(i);
            if (leader_[pc]) flushBefore(i);
            if (leader_[pc] && facts_known_) {
                now_.assign(factsAt(facts_, pc), factsAt(facts_, pc) + caches_.nregs);
                if (const auto g = guesses_.find(pc); g != guesses_.end()) {
                    before_loop[pc] = static_cast<int32_t>(a_.pos());
                    for (const auto& [r, k] : g->second) check(r, k, pc, wrong);
                }
            }
            if (leader_[pc]) sites_left_ = 0;
            settle(pc);
            arrive(pc);
            at[pc] = static_cast<int32_t>(a_.pos());
            pc_ = pc;
            exits_here_.clear();
            releases_here_.clear();
            const size_t jumps_before = jumps_.size();
            if (avoided(pc) ? otherwise(pc) : op(pc)) {
                fast_at.push_back(pc);
                is_fast[pc] = 1;
                // Where it goes on: where it jumps, and the next instruction unless it
                // only jumps.
                succ_from_[pc] = static_cast<uint32_t>(succ_.size());
                for (size_t j = jumps_before; j < jumps_.size(); ++j) succ_.push_back(jumps_[j].second);
                const Opc k = static_cast<Opc>(ops_[pc]);
                if (k != OpJump && k != OpJumpIfTrue && k != OpJumpIfFalse && i + 1 < starts_.size()) succ_.push_back(starts_[i + 1]);
                succ_to_[pc] = static_cast<uint32_t>(succ_.size());
                ++fast;
                // Its guards' way out (the interpreter runs it), and its register let go of.
                if (!exits_here_.empty() || !releases_here_.empty()) {
                    Later& l = later_.emplace_back();
                    l.pc = pc;
                    l.exits = exits_here_;
                    l.releases = releases_here_;
                    if (!releases_here_.empty() || anyPending(before_)) l.before = before_;
                }
                if (!keeps_) {
                    flushBefore(i + 1);
                    known_.clear();
                }
            } else {
                flushBefore(i);
                known_.clear();
                exitTo(pc);
                // (A throw is the interpreter's as a return is the caller's: the call stops there
                // and it goes on, once. A helper that throws for what it wasn't given is no
                // reason for each call of it to be the interpreter's from the start.)
                if (const Opc k = static_cast<Opc>(ops_[pc]); k != OpReturn && k != OpReturnUndef && k != OpThrow && k != OpThrowConst) whole = false;
            }
            if (facts_known_) {
                transfer(ops_.data() + pc, now_);
                narrow(ops_.data() + pc, false, now_);
            }
        }
        // Falling off the end (never, as compiled: a return ends each function).
        exitTo(static_cast<uint32_t>(ops_.size()));
        // (An empty function's its return alone: come into all the same, so that calls of it
        // needn't be the interpreter's.)
        if (fast == 0 && ops_[starts_[0]] != OpReturnUndef) return false;
        std::vector<std::pair<size_t, uint32_t>> not_numbers;
        for (const Later& l : later_) {
            const auto write_pending = [&] {
                for (const Known& k : l.before)
                    if (k.pending) write(k);
            };
            exits_here_.clear();
            if (!l.slow.empty()) {
                for (const size_t j : l.slow) a_.bind(j, a_.pos());
                write_pending();
                std::vector<size_t> held;
                if (l.same_a != l.same_b) {
                    // (The same string there already, as each time round a loop: nothing to count.)
                    a_.load(RAX, RBX, reg(l.same_a));
                    a_.load(RDX, RBX, reg(l.same_b));
                    a_.cmp(RDX, RAX);
                    held.push_back(a_.jcc(E));
                }
                callOut(l.fn, l.pc);
                if (l.number != kNoReg) {
                    a_.load(RAX, RBX, reg(l.number));
                    a_.cmp(RAX, R13);
                    not_numbers.emplace_back(a_.jcc(AE), l.pc);
                }
                reload(l.after);
                for (const size_t j : held) a_.bind(j, a_.pos());
                a_.bind(a_.jmp(), l.back);
            }
            // (Those before a call, then the call's own: the pending written already, their
            // machine registers lost.)
            if (!l.exits.empty()) {
                for (const size_t j : l.exits) a_.bind(j, a_.pos());
                write_pending();
                if (exits_here_.empty()) exitTo(l.pc);
            }
            if (!exits_here_.empty()) {
                for (const size_t j : exits_here_) a_.bind(j, a_.pos());
                exitTo(l.pc);
            }
            for (const auto& [j, d] : l.releases) {
                a_.bind(j, a_.pos());
                if (layout_.strings) {
                    // (Not its last holder, as a rule: one fewer, and nothing in machine
                    // registers lost. 11st.co.kr's loop over a string's characters let go of
                    // the string in each turn, by a call, and loaded seven of them again.)
                    payload(RDX);
                    a_.test64(RDX, RDX);
                    const size_t none = a_.jcc(E);
                    a_.cmpMem32Imm8(RDX, 0, 1);
                    const size_t last = a_.jcc(E);
                    a_.subMem32Imm8(RDX, 0, 1);
                    a_.bind(none, a_.pos());
                    a_.movImm(RAX, kUndefined);
                    a_.store(RBX, reg(d), RAX);
                    a_.bind(a_.jmp(), static_cast<size_t>(at[l.pc]));
                    a_.bind(last, a_.pos());
                }
                write_pending();
                a_.lea(RDI, RBX, reg(d));
                a_.movImm(RAX, reinterpret_cast<uint64_t>(&releaseRegister));
                a_.addImm8(RSP, -8);   // (the stack 16-aligned at the call)
                a_.callReg(RAX);
                a_.addImm8(RSP, 8);
                reload(l.before);
                a_.bind(a_.jmp(), static_cast<size_t>(at[l.pc]));
            }
        }
        // Coming in and going out cost about as much as several instructions here save
        // (more where the instruction it stops at allocates). So it's come into only
        // inside a loop that's all machine code (a loop's body is one stretch, from where
        // its back edge jumps to, to that jump) but for a return or a throw, which ends it
        // (React's loops all have an `if (x === null) throw Error(...)`), or where at least kRun instructions follow
        // straight on, whichever way a branch goes: a loop that calls out each turn, and
        // a few instructions between calls, stay the interpreter's.
        {
            std::vector<uint8_t> fast(ops_.size() + 1, 0);
            for (uint32_t pc : fast_at) fast[pc] = 1;
            std::vector<size_t> index(ops_.size() + 1, 0);   // an instruction's place in starts_
            for (size_t i = 0; i < starts_.size(); ++i) index[starts_[i]] = i;
            for (uint32_t pc : fast_at)
                for (const uint32_t t : succ(pc)) {
                    if (t > pc) continue;   // a back edge: the loop t..pc
                    bool all = true;
                    for (size_t k = index[t]; k <= index[pc] && all; ++k) all = fast[starts_[k]] != 0 || leaves(starts_[k]);
                    if (!all) continue;
                    for (size_t k = index[t]; k <= index[pc]; ++k)
                        if (fast[starts_[k]]) entry[starts_[k]] = at[starts_[k]];
                }
            // Straight on: the least that follow (forward only), from the end back.
            std::vector<uint32_t> run(ops_.size() + 1, 0);   // (0: not fast, as an end)
            for (size_t i = fast_at.size(); i-- > 0;) {
                const uint32_t pc = fast_at[i];
                uint32_t least = kRun;
                const std::span<const uint32_t> next = succ(pc);
                for (const uint32_t t : next)
                    least = std::min(least, t > pc && t < run.size() ? run[t] : 0u);   // (a back edge: as an end)
                if (next.empty()) least = 0;
                run[pc] = std::min<uint32_t>(least + 1, kRun);
                if (run[pc] >= kRun) entry[pc] = at[pc];
            }
        }
        // Not where the code counts on what the instruction before left in machine registers:
        // the interpreter goes on to the next place it doesn't.
        for (const uint32_t pc : starts_)
            if (known_at_[pc]) entry[pc] = -1;
        if (whole && at[0] >= 0) entry[0] = at[0];   // (called straight into, however short)
        else whole = false;
        if (facts_known_) checkEntries(at, entry, wrong);
        if (std::none_of(entry.begin(), entry.end(), [](int32_t e) { return e >= 0; })) return false;   // (nowhere worth coming in)
        for (const auto& [operand, target] : jumps_) {
            if (target >= at.size() || at[target] < 0 || known_at_[target]) return false;
            const bool into = facts_known_ && before_loop[target] >= 0 && operand < static_cast<size_t>(at[target]);
            a_.bind(operand, static_cast<size_t>(into ? before_loop[target] : at[target]));
        }
        for (const auto& [j, pc] : not_numbers) {
            a_.bind(j, a_.pos());
            a_.movImm(RCX, reinterpret_cast<uint64_t>(caches_.wrong));
            a_.storeImm32(RCX, 0, pc + 1);
            exitTo(*std::upper_bound(starts_.begin(), starts_.end(), pc));
        }
        // Guessed wrong: said so (which loop's), and the interpreter's.
        for (const auto& [j, pc] : wrong) {
            a_.bind(j, a_.pos());
            a_.movImm(RCX, reinterpret_cast<uint64_t>(caches_.wrong));
            a_.storeImm32(RCX, 0, pc + 1);
            exitTo(pc);
        }
        out = std::move(a_.b);
        return true;
    }

    [[nodiscard]] bool callsOut() const { return calls_out_; }

private:
    bool calls_out_ = false;
    const std::vector<uint32_t>& ops_;
    const std::vector<uint32_t>& starts_;
    const std::vector<uint64_t>& consts_;
    const Helpers& helpers_;
    const Layout& layout_;
    const Place* places_;
    Caches caches_;
    std::vector<uint8_t> avoid_;               // by instruction: not to be compiled (empty: none)
    std::vector<const Inline*> inlines_;       // by instruction: a call done in place (empty: none)
    // The interpreter's, but only once: the loop it's in is over.
    bool leaves(uint32_t pc) const {
        const Opc k = static_cast<Opc>(ops_[pc]);
        return k == OpReturn || k == OpReturnUndef || k == OpThrow;
    }
    bool avoided(uint32_t pc) const { return pc < avoid_.size() && avoid_[pc]; }
    Asm own_;
    Asm& a_;
    const Inline* in_place_ = nullptr;   // done in place in a caller (inlineCall): what it can't do, the call does
    size_t epilogue_ = 0;
    uint32_t pc_ = 0;
    uint32_t index_ = 0;   // the instruction's place in starts_
    std::vector<size_t> exits_here_;
    std::vector<std::pair<size_t, uint32_t>> releases_here_;
    std::vector<std::pair<size_t, uint32_t>> jumps_;
    // Where each compiled instruction goes on: succ_[succ_from_[pc] .. succ_to_[pc]).
    std::vector<uint32_t> succ_, succ_from_, succ_to_;
    std::span<const uint32_t> succ(uint32_t pc) const {
        if (pc >= succ_from_.size()) return {};
        return std::span<const uint32_t>(succ_).subspan(succ_from_[pc], succ_to_[pc] - succ_from_[pc]);
    }
    static constexpr uint32_t kRun = 16;
    static constexpr uint32_t kNoReg = 0xFFFFFFFFu;

    // What's known of the function's registers where the code is, within a stretch no jump
    // comes into: each value is always stored in its register too (so stopping anywhere
    // needs nothing of this), and read from a machine register where one has it. Without
    // it each step of a hash waited for the last one's number to be made a double, stored,
    // loaded and made whole again (11st.co.kr's page spent all its time so).
    struct Known {
        uint32_t reg = 0;
        bool plain = false;    // no reference held (nothing to let go of)
        bool number = false;
        int8_t x = -1;         // an xmm register with its double
        int8_t g = -1;         // a general one with its ToInt32 in the low half, or, `bits` set,
        uint8_t bits = 0;      // the value itself, whole, not -0, |value| <= 2^bits
        bool pending = false;  // only there: its register not written yet (see flush)
    };
    static constexpr size_t kKnown = 24;
    static constexpr int kGprs[] = {R8, R9, R10, R11, RDI, R15, RBP};   // (nothing else here keeps a value in them)
    static constexpr int kXmms[] = {2, 3, 4, 5, 6, 7};
    std::vector<Known> known_, before_;   // now, and where the instruction began
    bool keeps_ = false;                  // the instruction leaves known_ right (else it's forgotten)
    uint32_t pinned_g_ = 0, pinned_x_ = 0;
    std::vector<uint8_t> leader_, known_at_;   // by instruction: a jump's target; and entered with something known
    // Out of the straight way, after the rest: guards' exits, and the slow ways back in.
    struct Later {
        uint32_t pc = 0;
        std::vector<size_t> exits;
        std::vector<std::pair<size_t, uint32_t>> releases;
        std::vector<Known> before;
        std::vector<size_t> slow;
        Helpers::Fn fn = nullptr;
        size_t back = 0;
        std::vector<Known> after;
        uint32_t number = kNoReg;   // (the register it leaves a number in, as guessed: else out at the next instruction)
        uint32_t same_a = 0, same_b = 0;   // (differ: a move, nothing to do when both hold the same)
    };
    std::vector<Later> later_;

    Known* known(uint32_t r) {
        for (Known& k : known_)
            if (k.reg == r) return &k;
        return nullptr;
    }
    Known& know(uint32_t r) {
        if (Known* k = known(r)) return *k;
        if (known_.size() >= kKnown)   // (there's one: no more are pending than machine registers, but for copies)
            for (auto it = known_.begin(); it != known_.end(); ++it)
                if (!it->pending) { known_.erase(it); break; }
        known_.push_back(Known{.reg = r});
        return known_.back();
    }
    void forget(uint32_t r) { std::erase_if(known_, [r](const Known& k) { return k.reg == r; }); }
    bool isNumber(uint32_t r) { const Known* k = known(r); return (k && k->number) || fact(r, kNumber); }
    bool isPlain(uint32_t r) { const Known* k = known(r); return (k && k->plain) || fact(r, kPlain); }
    // How many instructions on from here register r is read, about: kFar when it's written
    // first, or not seen before the next place a jump comes to. (Told from the operands
    // alone, a number or a place taken for a register now and then: it only picks which
    // value to keep at hand.)
    static constexpr uint32_t kFar = 96;
    uint32_t nextUse(uint32_t r) const {
        for (uint32_t i = index_ + 1, n = 1; i < starts_.size() && n < kFar; ++i, ++n) {
            const uint32_t pc = starts_[i], end = i + 1 < starts_.size() ? starts_[i + 1] : static_cast<uint32_t>(ops_.size());
            if (leader_[pc]) return kFar - 1;   // (nothing's kept past it)
            const Opc k = static_cast<Opc>(ops_[pc]);
            const bool reads_first = k == OpSetElem || k == OpSetNamed || k == OpAddInPlace || (k >= OpJRStrictEqT && k <= OpJIGeF);
            for (uint32_t j = pc + (reads_first ? 1 : 2); j < end; ++j)
                if (ops_[j] == r) return n;
            if (!reads_first && pc + 1 < end && ops_[pc + 1] == r) return kFar;
        }
        return kFar - 1;
    }
    // Of the machine registers `of` this instruction doesn't use, the one whose values are
    // wanted again last.
    template <size_t N>
    int furthest(const int (&of)[N], uint32_t pinned, int8_t Known::*where) const {
        int best = -1;
        uint32_t best_use = 0;
        for (const int m : of) {
            if (pinned >> m & 1) continue;
            uint32_t use = kFar;
            for (const Known& k : known_)
                if (k.*where == m) use = std::min(use, nextUse(k.reg));
            if (best < 0 || use > best_use) best = m, best_use = use;
        }
        return best;
    }
    // A machine register to keep a value in: one with nothing, else the one wanted again
    // last (not one this instruction uses).
    int takeG() {
        for (const int g : kGprs)
            if (!(pinned_g_ >> g & 1) && std::none_of(known_.begin(), known_.end(), [g](const Known& k) { return k.g == g; })) return pinG(g);
        const int g = furthest(kGprs, pinned_g_ | pendingG(), &Known::g);
        for (Known& k : known_)
            if (k.g == g) k.g = -1, k.bits = 0;
        return pinG(g);
    }
    int takeX() {
        for (const int x : kXmms)
            if (!(pinned_x_ >> x & 1) && std::none_of(known_.begin(), known_.end(), [x](const Known& k) { return k.x == x; })) return pinX(x);
        const int x = furthest(kXmms, pinned_x_, &Known::x);
        for (Known& k : known_)
            if (k.x == x) k.x = -1;
        return pinX(x);
    }
    int pinG(int g) { pinned_g_ |= 1u << g; return g; }
    int pinX(int x) { pinned_x_ |= 1u << x; return x; }
    // Whole numbers just worked out stay in machine registers only, `pending`, till something
    // reads the function's register otherwise: most are the middle of a sum, the next step's
    // alone (a hash's each cost a conversion and a store more than its own work). Written
    // before anything that isn't known to look for them here (knowsPending), wherever a jump
    // comes in or goes out, and on each way out of an instruction as they were at its start.
    uint32_t pendingG() const {
        uint32_t m = 0;
        for (const Known& k : known_)
            if (k.pending) m |= 1u << k.g;
        return m;
    }
    void write(const Known& k) {
        a_.xorpd(XMM0, XMM0);
        a_.cvtsi2sd64(XMM0, k.g);
        a_.storeX(RBX, reg(k.reg), XMM0);
    }
    // (What nothing reads any more isn't written at all: its register keeps the plain value
    // it had. Most of what a hash works out is read once: 11st.co.kr's spent half its time
    // writing the rest.)
    void letGo(Known& k, size_t i) {
        k.pending = false;
        if (wanted(k.reg, i)) return write(k);
        k.g = k.x = -1;
        k.bits = 0;
        k.number = false;
    }
    void flushBefore(size_t i) {
        for (Known& k : known_)
            if (k.pending) letGo(k, i);
    }
    void flush(uint32_t r) {
        if (Known* k = known(r); k && k->pending) {
            write(*k);
            k->pending = false;
        }
    }
    static bool anyPending(const std::vector<Known>& ks) {
        return std::any_of(ks.begin(), ks.end(), [](const Known& k) { return k.pending; });
    }
    // The instructions that take what they need of pending registers from where it is.
    bool knowsPending(uint32_t pc) const {
        if (in_place_ || avoided(pc)) return false;
        switch (static_cast<Opc>(ops_[pc])) {
            case OpSite: case OpUndef: case OpNull: case OpTrue: case OpFalse: case OpEmpty: case OpInt: case OpToNumeric: case OpPlus:
            case OpBitNot: case OpAddInPlace: case OpBAdd: case OpBSub: case OpBMul: case OpBDiv: case OpIAdd: case OpISub: case OpInc: case OpDec:
            case OpBBitAnd: case OpBBitOr: case OpBBitXor: case OpBShl: case OpBShr: case OpBUShr:
            case OpIBitAnd: case OpIBitOr: case OpIBitXor: case OpIShl: case OpIShr: case OpIUShr: return true;
            case OpConst: return ops_[pc + 2] < consts_.size() && consts_[ops_[pc + 2]] < kCounted;
            case OpMov: case OpLoadLex: {
                const auto k = std::find_if(known_.begin(), known_.end(), [&](const Known& x) { return x.reg == ops_[pc + 2]; });
                return k != known_.end() && k->pending;
            }
            case OpGetElem: return layout_.known && helpers_.get_elem;
            case OpSetElem: return layout_.known && helpers_.set_elem;
            case OpLoadFree: return layout_.known && places_ && helpers_.load_free;
            default: return false;
        }
    }
    // An instruction takes three general registers at most (its two sides, its result):
    // so many are left with nothing pending.
    static constexpr int kMostPending = static_cast<int>(7) - 3;
    void settle(uint32_t pc) {
        static_assert(std::size(kGprs) == 7);
        if (!knowsPending(pc)) return flushBefore(index_);
        for (uint32_t m = pendingG(); std::popcount(m) > kMostPending; m = pendingG()) {
            uint32_t others = 0;
            for (const int g : kGprs)
                if (!(m >> g & 1)) others |= 1u << g;
            // (Not what this very instruction reads, while there's another: the search looks
            // from the next one on.)
            const Uses u = usesOf(ops_.data() + pc);
            uint32_t mine = 0;
            for (const Known& k : known_)
                if (k.pending && (u.reads_it(k.reg) || (ops_[pc] == OpAddInPlace && k.reg == ops_[pc + 1]))) mine |= 1u << k.g;
            if ((m & ~mine) != 0) others |= mine;
            const int g = furthest(kGprs, others, &Known::g);
            for (Known& k : known_)
                if (k.g == g && k.pending) letGo(k, index_);
        }
    }

    // ── What's still read ──

    // What an instruction does with the function's registers: those it reads (up to three,
    // and `count` from `first` on), the one it writes for good, and where it goes on.
    struct Uses {
        bool any = true;       // not told here: it may read any of them
        bool on = true;        // goes on to the next instruction
        uint32_t def = kNoReg, reads[3] = {kNoReg, kNoReg, kNoReg};
        uint32_t first = 0, count = 0, to = kNoReg;
        [[nodiscard]] bool reads_it(uint32_t r) const { return r == reads[0] || r == reads[1] || r == reads[2] || (r >= first && r - first < count); }
    };
    static Uses usesOf(const uint32_t* o) {
        Uses u;
        u.any = false;
        const Opc k = static_cast<Opc>(o[0]);
        const auto takes = [&](uint32_t a, uint32_t b = kNoReg, uint32_t c = kNoReg) { u.reads[0] = a, u.reads[1] = b, u.reads[2] = c; };
        if (k >= OpBAdd && k <= OpBNe) return u.def = o[1], takes(o[2], o[3]), u;
        if (k >= OpIAdd && k <= OpIMod) return u.def = o[1], takes(o[2]), u;
        if (k >= OpJRStrictEqT && k <= OpJRGeF) return u.to = o[3], takes(o[1], o[2]), u;
        if (k >= OpJIStrictEqT && k <= OpJIGeF) return u.to = o[3], takes(o[1]), u;
        switch (k) {
            case OpSite: case OpLoop: return u;
            case OpUndef: case OpNull: case OpTrue: case OpFalse: case OpEmpty: case OpInt: case OpConst: case OpLoadFree: case OpLoadThis: case OpLoadCap:
                u.def = o[1];
                return u;
            case OpMov: case OpLoadLex: case OpGetNamed: case OpNot: case OpNeg: case OpPlus: case OpBitNot: case OpToNumeric: case OpInc: case OpDec:
                u.def = o[1];
                takes(o[2]);
                return u;
            case OpGetElem: u.def = o[1]; takes(o[2], o[3]); return u;
            case OpSetNamed: takes(o[1], o[3]); return u;
            case OpSetElem: takes(o[1], o[2], o[3]); return u;
            case OpAddInPlace: takes(o[1], o[2]); return u;
            case OpStoreCap: case OpInitCap: takes(o[2]); return u;
            case OpCall: u.def = o[1]; takes(o[2], o[3]); u.first = o[4]; u.count = o[5]; return u;
            case OpNew: u.def = o[1]; takes(o[2]); u.first = o[3]; u.count = o[4]; return u;
            case OpJump: u.to = o[1]; u.on = false; return u;
            case OpJumpIfTrue: case OpJumpIfFalse: case OpJumpIfNullish: case OpJumpIfNotNullish: case OpJumpIfNull: case OpJumpIfNotNull: case OpJumpIfNotUndef:
                u.to = o[2];
                takes(o[1]);
                return u;
            case OpReturn: case OpThrow: u.on = false; takes(o[1]); return u;
            case OpReturnUndef: u.on = false; return u;
            default: u.any = true; return u;
        }
    }
    // Which registers are read again from where each jump goes: a bit each, `live_words_`
    // words a place (by instruction, through live_at_). Worked out at the first question,
    // from the end back till nothing's added.
    std::vector<uint32_t> live_at_;
    std::vector<uint64_t> live_;
    size_t live_words_ = 0;
    int8_t live_known_ = 0;   // (-1: can't be told, all are)
    bool findLive() {
        if (live_known_ != 0) return live_known_ > 0;
        live_known_ = -1;
        if (caches_.tries) return false;   // (an error in the middle goes on at the catch)
        std::vector<Uses> uses;
        uses.reserve(starts_.size());
        uint32_t most = 0, places = 0;
        const auto see = [&](uint32_t r) { if (r != kNoReg) most = std::max(most, r + 1); };
        live_at_.assign(ops_.size() + 1, 0);
        for (const uint32_t pc : starts_) {
            const Uses& u = uses.emplace_back(usesOf(ops_.data() + pc));
            if (leader_[pc]) live_at_[pc] = places++;
            if (u.any) continue;
            see(u.def);
            for (const uint32_t r : u.reads) see(r);
            if (u.count) see(u.first + u.count - 1);
            if (u.to != kNoReg && (u.to >= leader_.size() || !leader_[u.to])) return false;
        }
        live_words_ = (most + 63) / 64;
        if (most > 4096 || live_words_ == 0) return false;
        live_.assign(places * live_words_, 0);
        std::vector<uint64_t> now(live_words_);
        for (int round = 0; round < 12; ++round) {
            bool grew = false;
            std::fill(now.begin(), now.end(), ~0ull);   // (past the end: never, but nothing's told there)
            for (size_t i = starts_.size(); i-- > 0;) {
                const Uses& u = uses[i];
                const uint32_t pc = starts_[i];
                if (u.any) {
                    std::fill(now.begin(), now.end(), ~0ull);
                } else {
                    if (!u.on) std::fill(now.begin(), now.end(), 0);
                    if (u.to != kNoReg)
                        for (size_t w = 0; w < live_words_; ++w) now[w] |= live_[live_at_[u.to] * live_words_ + w];
                    if (u.def != kNoReg) now[u.def / 64] &= ~(1ull << u.def % 64);
                    const auto add = [&](uint32_t r) { if (r != kNoReg) now[r / 64] |= 1ull << r % 64; };
                    for (const uint32_t r : u.reads) add(r);
                    for (uint32_t r = 0; r < u.count; ++r) add(u.first + r);
                }
                if (leader_[pc])
                    for (size_t w = 0; w < live_words_; ++w) {
                        uint64_t& at = live_[live_at_[pc] * live_words_ + w];
                        grew |= (now[w] & ~at) != 0;
                        at |= now[w];
                    }
            }
            if (!grew) {
                live_known_ = 1;
                return true;
            }
        }
        return false;
    }
    [[nodiscard]] bool liveAt(uint32_t r, uint32_t pc) const {
        return r / 64 >= live_words_ || (live_[live_at_[pc] * live_words_ + r / 64] >> r % 64 & 1);
    }
    // Whether register r may be read by instruction i (its place in starts_) or after it,
    // before it's written again.
    bool wanted(uint32_t r, size_t i) {
        if (!findLive()) return true;
        for (size_t n = 0; i < starts_.size() && n < 200; ++i, ++n) {
            const uint32_t pc = starts_[i];
            if (leader_[pc]) return liveAt(r, pc);
            const Uses u = usesOf(ops_.data() + pc);
            if (u.any || u.reads_it(r)) return true;
            if (u.to != kNoReg && liveAt(r, u.to)) return true;
            if (u.def == r || !u.on) return false;
        }
        return true;
    }

    // ── What a loop's registers hold ──

    // What's known to be in each register however the code got here, by the instructions
    // alone (each a part of the next): no reference, a number, a whole one a little past 32
    // bits at most (a counter just counted up), a whole one of 32 bits; not -0 either. Kept
    // across jumps, where Known isn't: a loop's first use of each asked again every turn.
    // What only the turns before say (a hash's a to h: whole from the first turn on, but
    // read from an array before it) is guessed, checked on the way into the loop, and where
    // the interpreter comes in.
    static constexpr uint8_t kPlain = 1, kNumber = 3, kWide = 7, kInt32 = 15;
    static constexpr int32_t kWideBy = 1 << 20;
    using Facts = std::vector<uint8_t>;
    bool facts_known_ = false;
    std::vector<uint32_t> place_at_;   // a leader's place in these
    Facts sure_, facts_, now_;         // by leader and register: without guesses, with them; and here
    std::unordered_map<uint32_t, std::vector<std::pair<uint32_t, uint8_t>>> guesses_;   // a loop's start: what's to be checked
    const uint8_t* factsAt(const Facts& f, uint32_t pc) const { return f.data() + place_at_[pc] * static_cast<size_t>(caches_.nregs); }
    bool fact(uint32_t r, uint8_t k) const { return r < now_.size() && (now_[r] & k) == k; }

    // The registers an instruction writes (kNoReg: none); false: not told, any.
    static bool writes(const uint32_t* o, uint32_t& d, uint32_t& e) {
        d = e = kNoReg;
        if (const Uses u = usesOf(o); !u.any) {
            d = o[0] == OpAddInPlace ? o[1] : u.def;
            return true;
        }
        switch (static_cast<Opc>(o[0])) {
            case OpTypeof: case OpTypeIs: case OpBin: case OpClosure: case OpNewObject: case OpArgLen: case OpArgElem: case OpForInPrep: case OpIterGet: d = o[1]; return true;
            case OpForInNext: case OpIterNext: d = o[2]; return true;
            case OpLoadCallee: d = o[1]; e = o[2]; return true;
            case OpStoreFree: case OpCheckLex: case OpArrayPush: case OpArrayHole: case OpDefineNamed: return true;
            default: return false;
        }
    }
    // What the instruction leaves in the register it writes. (BigInts: with a number on the
    // other side, or by + or >>>, an error; two of them another.)
    uint8_t leavesIn(const uint32_t* o, const Facts& s) const {
        const auto of = [&](uint32_t r) -> uint8_t { return r < s.size() ? s[r] : 0; };
        const auto num = [&](uint32_t r) { return (of(r) & kNumber) == kNumber; };
        switch (static_cast<Opc>(o[0])) {
            case OpUndef: case OpNull: case OpTrue: case OpFalse: case OpEmpty: case OpNot: case OpTypeIs:
            case OpBLt: case OpBGt: case OpBLe: case OpBGe: case OpBStrictEq: case OpBStrictNe: case OpBEq: case OpBNe:
            case OpILt: case OpIGt: case OpILe: case OpIGe: case OpIStrictEq: case OpIStrictNe: return kPlain;
            case OpInt: return o[2] <= 0x7FFFFFFFu ? kInt32 : kNumber;
            case OpConst: {
                if (o[2] >= consts_.size() || consts_[o[2]] >= kCounted) return 0;
                if (consts_[o[2]] >= kTagBase) return kPlain;
                double v;
                std::memcpy(&v, &consts_[o[2]], sizeof v);
                return v >= -2147483648.0 && v <= 2147483647.0 && doubleBits(static_cast<double>(static_cast<int32_t>(v))) == consts_[o[2]] ? kInt32 : kNumber;
            }
            case OpMov: case OpLoadLex: return of(o[2]);
            case OpToNumeric: return num(o[2]) ? of(o[2]) : 0;
            case OpPlus: return num(o[2]) ? of(o[2]) : kNumber;
            case OpNeg: case OpDec: return num(o[2]) ? kNumber : 0;
            case OpBitNot: return num(o[2]) ? kInt32 : 0;
            case OpInc: return of(o[2]) == kInt32 ? kWide : num(o[2]) ? kNumber : 0;
            case OpIAdd: {
                const int32_t by = static_cast<int32_t>(o[3]);
                return of(o[2]) == kInt32 && by >= 0 && by <= kWideBy ? kWide : num(o[2]) ? kNumber : 0;
            }
            case OpBAdd: return num(o[2]) && num(o[3]) ? kNumber : 0;
            case OpAddInPlace: return num(o[1]) && num(o[2]) ? kNumber : 0;
            case OpBSub: case OpBMul: case OpBDiv: case OpBMod: return num(o[2]) || num(o[3]) ? kNumber : 0;
            case OpISub: case OpIMod: case OpBUShr: return kNumber;
            case OpBBitAnd: case OpBBitOr: case OpBBitXor: case OpBShl: case OpBShr: return num(o[2]) || num(o[3]) ? kInt32 : 0;
            case OpIBitAnd: case OpIBitOr: case OpIBitXor: case OpIShl: case OpIShr: return kInt32;
            case OpIUShr: return (o[3] & 31) != 0 ? kInt32 : kNumber;
            default: return 0;
        }
    }
    void transfer(const uint32_t* o, Facts& s) const {
        uint32_t d, e;
        if (!writes(o, d, e)) return std::fill(s.begin(), s.end(), uint8_t{0});
        if (d == kNoReg) return;
        const uint8_t k = leavesIn(o, s);
        if (d < s.size()) s[d] = k;
        if (e < s.size()) s[e] = 0;
    }
    // After a jump's compare, one way or the other: a counter below a whole number is one
    // of 32 bits again.
    void narrow(const uint32_t* o, bool taken, Facts& s) const {
        const Opc k = static_cast<Opc>(o[0]);
        const bool imm = k >= OpJILtT && k <= OpJIGeF, regs = k >= OpJRLtT && k <= OpJRGeF;
        if (!imm && !regs) return;
        const uint32_t n = k - (imm ? OpJILtT : OpJRLtT);   // (<, <=, >, >=: each when true, when false)
        const bool holds = ((n & 1) == 0) == taken, less = (n < 4) == holds;
        const auto of = [&](uint32_t r) -> uint8_t { return r < s.size() ? s[r] : 0; };
        const uint32_t low = less || imm ? o[1] : o[2];
        if (imm ? !less : of(less ? o[2] : o[1]) != kInt32) return;
        if (of(low) == kWide) s[low] = kInt32;
    }
    // Where it may go besides on.
    static uint32_t goesTo(const uint32_t* o) {
        switch (static_cast<Opc>(o[0])) {
            case OpTakeItems: return o[4];
            case OpForInNext: case OpIterNext: return o[3];
            default: return usesOf(o).to;
        }
    }
    static bool goesOn(const uint32_t* o) { return o[0] != OpThrowConst && usesOf(o).on; }

    // `out`, by leader, till nothing changes: from all known back to what holds. With
    // guesses, a register a loop writes is at its start what the turns before leave it, when
    // that's a number.
    bool solve(Facts& out, bool guess, size_t places, const std::vector<uint32_t>& last, const std::vector<Facts>& written) {
        const size_t n = caches_.nregs;
        out.assign(places * n, kInt32);
        Facts back(places * n, kInt32), forth, next, s(n), t(n);
        for (int round = 0; round < 24; ++round) {
            bool changed = false;
            forth.assign(places * n, kInt32);
            next.assign(places * n, kInt32);
            for (size_t r = 0; r < n; ++r) s[r] = r < caches_.nparams ? 0 : kPlain;
            bool here = true;
            const auto meet = [&](Facts& at, uint32_t pc, const Facts& with) {
                uint8_t* const to = at.data() + place_at_[pc] * n;
                for (size_t r = 0; r < n; ++r) to[r] &= with[r];
            };
            for (size_t i = 0; i < starts_.size(); ++i) {
                const uint32_t pc = starts_[i];
                const uint32_t* const o = ops_.data() + pc;
                if (leader_[pc]) {
                    if (here) meet(forth, pc, s);
                    const size_t p = place_at_[pc];
                    const uint8_t level = guess ? levelOf(pc) : 0;
                    if (guess && last[p] != 0) guesses_.erase(pc);
                    for (size_t r = 0; r < n; ++r) {
                        const uint8_t f = forth[p * n + r], b = back[p * n + r];
                        uint8_t k = f & b;
                        if (level && last[p] != 0 && written[p][r] && (!liveKnown() || liveAt(static_cast<uint32_t>(r), pc))) {
                            const uint8_t g = level > 1 ? b : b & kNumber;
                            if ((g & kNumber) == kNumber && (g & ~k)) {
                                guesses_[pc].emplace_back(static_cast<uint32_t>(r), g & static_cast<uint8_t>(~k) & ~kNumber ? kInt32 : kNumber);
                                k |= g;
                            }
                        }
                        uint8_t& was = out[p * n + r];
                        changed |= was != k;
                        was = k;
                        s[r] = k;
                    }
                }
                transfer(o, s);
                if (const uint32_t to = goesTo(o); to != kNoReg) {
                    if (to >= leader_.size() || !leader_[to]) return false;
                    t = s;
                    narrow(o, true, t);
                    meet(to <= pc ? next : forth, to, t);
                }
                narrow(o, false, s);
                here = goesOn(o);
            }
            if (!changed && round > 0) return true;
            back.swap(next);
        }
        return false;
    }
    bool liveKnown() { return findLive(); }
    // How far a loop's start is guessed at: 2 whole numbers too, 1 numbers, 0 nothing.
    uint8_t levelOf(uint32_t pc) const {
        if (!caches_.wrong) return 0;
        const auto n = static_cast<size_t>(std::count(caches_.guessed_wrong.begin(), caches_.guessed_wrong.end(), pc));
        return caches_.guessed_wrong.size() >= 8 || n >= 2 ? 0 : static_cast<uint8_t>(2 - n);
    }
    void findFacts() {
        if (in_place_ || caches_.tries || caches_.nregs == 0) return;
        const size_t n = caches_.nregs;
        size_t places = 0;
        bool loops = false;
        place_at_.assign(ops_.size() + 1, 0);
        for (const uint32_t pc : starts_) {
            if (ops_[pc] == OpEndFinally) return;
            if (leader_[pc]) place_at_[pc] = static_cast<uint32_t>(places++);
        }
        std::vector<uint32_t> last(places, 0);   // (index + 1 of the last jump back there)
        for (size_t i = 0; i < starts_.size(); ++i)
            if (const uint32_t to = goesTo(ops_.data() + starts_[i]); to != kNoReg && to <= starts_[i]) {
                if (!leader_[to]) return;
                last[place_at_[to]] = static_cast<uint32_t>(i + 1);
                loops = true;
            }
        if (!loops || places * n > 1u << 18) return;
        std::vector<Facts> written(places);
        for (size_t i = 0; i < starts_.size(); ++i) {
            if (!leader_[starts_[i]] || last[place_at_[starts_[i]]] == 0) continue;
            Facts& w = written[place_at_[starts_[i]]];
            w.assign(n, 0);
            for (size_t j = i; j < last[place_at_[starts_[i]]]; ++j) {
                uint32_t d, e;
                if (!writes(ops_.data() + starts_[j], d, e)) {
                    std::fill(w.begin(), w.end(), uint8_t{0});
                    break;
                }
                if (d < n) w[d] = 1;
                if (e < n) w[e] = 1;
            }
        }
        if (!solve(sure_, false, places, last, written)) return;
        if (!solve(facts_, true, places, last, written)) {
            facts_ = sure_;
            guesses_.clear();
        }
        facts_known_ = true;
        now_.assign(n, 0);
        for (size_t r = caches_.nparams; r < n; ++r) now_[r] = kPlain;
    }
    // Register r is that kind, else to `wrong` for the loop at pc.
    void check(uint32_t r, uint8_t k, uint32_t pc, std::vector<std::pair<size_t, uint32_t>>& wrong) {
        a_.load(RAX, RBX, reg(r));
        if (k & ~kNumber) {   // (a tag's bits are a NaN's, no whole number)
            a_.movqToX(XMM0, RAX);
            a_.cvttsd2si64(RCX, XMM0);
            a_.movsxd(RDX, RCX);
            a_.cmp(RDX, RCX);
            wrong.emplace_back(a_.jcc(NE), pc);
            a_.xorpd(XMM1, XMM1);
            a_.cvtsi2sd64(XMM1, RDX);
            a_.movqFromX(RCX, XMM1);
            a_.cmp(RCX, RAX);
            wrong.emplace_back(a_.jcc(NE), pc);
        } else {
            a_.cmp(RAX, (k & 2) != 0 ? R13 : R14);
            wrong.emplace_back(a_.jcc(AE), pc);
        }
    }
    // Where the interpreter comes in, what's only guessed there is checked first. (Not at
    // every instruction: runVm comes in at a call's start and at a loop's next turn.)
    void checkEntries(const std::vector<int32_t>& at, std::vector<int32_t>& entry, std::vector<std::pair<size_t, uint32_t>>& wrong) {
        if (guesses_.empty()) return;
        const size_t n = caches_.nregs;
        Facts with(n, 0), sure(n, 0);
        for (size_t r = caches_.nparams; r < n; ++r) with[r] = sure[r] = kPlain;
        std::vector<std::pair<size_t, uint32_t>> out;
        const auto comesIn = [&](size_t i) { return i == 0 || ops_[starts_[i - 1]] == OpLoop; };
        for (size_t i = 0; i < starts_.size(); ++i) {
            const uint32_t pc = starts_[i];
            if (leader_[pc]) {
                with.assign(factsAt(facts_, pc), factsAt(facts_, pc) + n);
                sure.assign(factsAt(sure_, pc), factsAt(sure_, pc) + n);
            }
            if (entry[pc] >= 0) {
                const bool loop = guesses_.contains(pc);
                const int32_t to = at[pc];
                bool any = false;
                for (uint32_t r = 0; r < n; ++r) {
                    uint8_t k = with[r] & static_cast<uint8_t>(~sure[r]);
                    if (k == 0) continue;
                    if (!wanted(r, i)) k &= kPlain;   // (read no more, it may be anything held without a count)
                    if (k == 0) continue;
                    if (!any) {
                        any = true;
                        if (!comesIn(i)) {
                            entry[pc] = -1;
                            break;
                        }
                        entry[pc] = static_cast<int32_t>(a_.pos());
                    }
                    check(r, k & ~kNumber ? kInt32 : (k & 2) != 0 ? kNumber : kPlain, pc, loop ? wrong : out);
                }
                if (any && entry[pc] >= 0) a_.bind(a_.jmp(), static_cast<size_t>(to));
            }
            transfer(ops_.data() + pc, with);
            narrow(ops_.data() + pc, false, with);
            transfer(ops_.data() + pc, sure);
            narrow(ops_.data() + pc, false, sure);
        }
        for (const auto& [j, pc] : out) {
            a_.bind(j, a_.pos());
            exitTo(pc);
        }
    }
    // Register i, whole by what's known here, in a general register (its `bits` set). False: it isn't known so.
    bool exact(uint32_t i) {
        if (const Known* k = known(i); k && k->bits != 0) {
            pinG(k->g);
            return true;
        }
        if (!fact(i, kWide)) return false;
        const Known* const k = known(i);
        const int x = k && k->x >= 0 ? k->x : XMM0;
        const int g = takeG();
        if (x == XMM0) a_.loadX(XMM0, RBX, reg(i));
        a_.cvttsd2si64(g, x);
        Known& n = know(i);
        n.g = static_cast<int8_t>(g);
        n.bits = fact(i, kInt32) ? 31 : 32;
        n.number = n.plain = true;
        return true;
    }
    void begin() {
        before_ = known_;
        keeps_ = false;
        pinned_g_ = pinned_x_ = 0;
    }
    // Register i, a number (else out), in an xmm register.
    int numberIn(uint32_t i) {
        Known* k = known(i);
        if (k && k->x >= 0) return pinX(k->x);
        const bool sure = isNumber(i);
        const int x = takeX();
        if (k && k->pending) {
            a_.xorpd(x, x);
            a_.cvtsi2sd64(x, k->g);
        } else if (sure) {
            a_.loadX(x, RBX, reg(i));
        } else {
            a_.load(RAX, RBX, reg(i));
            a_.cmp(RAX, R13);
            guard(AE);
            a_.movqToX(x, RAX);
        }
        Known& n = know(i);
        n.x = static_cast<int8_t>(x);
        n.number = n.plain = true;
        return x;
    }
    // ToInt32 of register i (a number, or undefined: 0; else out) in a general one's low half.
    int intIn(uint32_t i) {
        Known* k = known(i);
        if (k && k->g >= 0) return pinG(k->g);
        if (exact(i)) return known(i)->g;
        const int g = takeG();
        const int from = k ? k->x : -1;
        if (from >= 0 || isNumber(i)) {
            if (from < 0) a_.loadX(XMM0, RBX, reg(i));
            whole(g, from >= 0 ? from : XMM0);
            guard(E);
        } else {
            wholeOrUndefined(g, i, true);
        }
        Known& n = know(i);
        n.g = static_cast<int8_t>(g);
        n.bits = 0;
        n.plain = true;
        return g;
    }
    // (E: too big for 64 bits, or not a number: the interpreter's.)
    void whole(int g, int x) {
        a_.cvttsd2si64(g, x);
        a_.movImm(RCX, 0x8000000000000000ull);
        a_.cmp(g, RCX);
    }
    void wholeOrUndefined(int g, uint32_t i, bool guarded) {
        static_assert(kUndefined == kTagBase);
        a_.load(RAX, RBX, reg(i));
        a_.cmp(RAX, R13);
        const size_t number = a_.jcc(B);
        if (guarded) guard(NE);
        a_.movImm32(g, 0);
        const size_t done = a_.jmp();
        a_.bind(number, a_.pos());
        a_.movqToX(XMM0, RAX);
        if (guarded) {
            whole(g, XMM0);
            guard(E);
        } else {
            a_.cvttsd2si64(g, XMM0);
        }
        a_.bind(done, a_.pos());
    }
    // The machine registers as `k` has them, from the function's (after a call).
    void reload(const std::vector<Known>& k) {
        uint32_t done_g = 0, done_x = 0;
        for (const Known& n : k) {
            if (n.g >= 0 && !(done_g >> n.g & 1)) {
                done_g |= 1u << n.g;
                wholeOrUndefined(n.g, n.reg, false);
            }
            if (n.x >= 0 && !(done_x >> n.x & 1)) {
                done_x |= 1u << n.x;
                a_.loadX(n.x, RBX, reg(n.reg));
            }
        }
    }
    // The register written, letting go of what it holds first (the instruction again after).
    void destination(uint32_t d) {
        if (!isPlain(d)) plainDest(d);
    }
    // rax, a 32-bit result, as d's value.
    void putInt32(uint32_t d, bool is_unsigned) {
        const int g = takeG();
        if (is_unsigned) a_.mov32(g, RAX);
        else a_.movsxd(g, RAX);
        putWhole(d, g, is_unsigned ? 32 : 31);
    }
    void putWhole(uint32_t d, int g, uint8_t bits) {
        if (in_place_) {
            a_.xorpd(XMM0, XMM0);   // (the conversion keeps the upper half: it would wait for whatever was there)
            a_.cvtsi2sd64(XMM0, g);
            a_.storeX(RBX, reg(d), XMM0);
        }
        forget(d);
        Known& n = know(d);
        n.pending = !in_place_;
        n.g = static_cast<int8_t>(g);
        n.bits = bits;
        n.number = n.plain = true;
    }
    // xmm0, a result, as d's value (a NaN the one kept in Values).
    // `no_new_nan`: a sum with a side that's finite, which is a NaN only as the other is.
    void putDouble(uint32_t d, bool no_new_nan = false) {
        if (!no_new_nan) {
            a_.ucomisd(XMM0, XMM0);
            const size_t ok = a_.jcc(NP);
            a_.movImm(RAX, kNaN);
            a_.movqToX(XMM0, RAX);
            a_.bind(ok, a_.pos());
        }
        a_.storeX(RBX, reg(d), XMM0);
        forget(d);
        const int x = takeX();
        a_.movapd(x, XMM0);
        Known& n = know(d);
        n.x = static_cast<int8_t>(x);
        n.number = n.plain = true;
    }
    bool finite(uint32_t r) {
        const Known* k = known(r);
        return (k && k->bits != 0) || fact(r, kWide);
    }
    // d = a + b or a - b, both whole and known: worked out whole. False: not both.
    bool wholeSum(uint32_t d, uint32_t a, uint32_t b, bool minus) {
        if (!finite(a) || !finite(b) || !exact(a) || !exact(b)) return false;
        const Known *ka = known(a), *kb = known(b);
        if (!ka || !kb || ka->bits == 0 || kb->bits == 0 || ka->bits > 50 || kb->bits > 50) return false;
        const uint8_t bits = static_cast<uint8_t>(std::max(ka->bits, kb->bits) + 1);
        const int ga = pinG(ka->g), gb = pinG(kb->g);
        destination(d);
        const int g = takeG();
        a_.mov(g, ga);
        if (minus) a_.sub64(g, gb);
        else a_.add64(g, gb);
        putWhole(d, g, bits);
        return true;
    }
    bool wholeSum(uint32_t d, uint32_t a, int32_t imm) {
        exact(a);
        const Known* ka = known(a);
        if (!ka || ka->bits == 0 || ka->bits > 50) return false;
        const uint8_t bits = static_cast<uint8_t>(std::max<int>(ka->bits, 31) + 1);
        const int ga = pinG(ka->g);
        destination(d);
        const int g = takeG();
        a_.mov(g, ga);
        a_.addImm32(g, imm);
        putWhole(d, g, bits);
        return true;
    }
    // What this instruction leaves in d is next used as an element's place (a[n - 1]).
    bool nextAPlace(uint32_t d) const {
        for (uint32_t i = index_ + 1, n = 1; i < starts_.size() && n < 12; ++i, ++n) {
            const uint32_t pc = starts_[i], end = i + 1 < starts_.size() ? starts_[i + 1] : static_cast<uint32_t>(ops_.size());
            if (leader_[pc]) return false;
            const Opc k = static_cast<Opc>(ops_[pc]);
            if (k == OpGetElem && ops_[pc + 3] == d) return true;
            if (k == OpSetElem && ops_[pc + 2] == d) return true;
            for (uint32_t j = pc + 1; j < end; ++j)
                if (ops_[j] == d) return false;
        }
        return false;
    }
    // Register i known whole from here on, if it is (32 bits, not -0; else out): a loop's
    // counter, for the places counted from it, each a sum in doubles and a conversion there
    // and back otherwise.
    void makeWhole(uint32_t i) {
        if (exact(i)) return;
        const int x = numberIn(i);
        const int g = takeG();
        a_.cvttsd2si64(g, x);
        a_.movsxd(g, g);
        a_.xorpd(XMM1, XMM1);
        a_.cvtsi2sd64(XMM1, g);
        a_.movqFromX(RAX, XMM1);
        a_.movqFromX(RCX, x);
        a_.cmp(RAX, RCX);
        guard(NE);
        Known& n = know(i);
        n.plain = n.number = true;
        n.g = static_cast<int8_t>(g);
        n.bits = 31;
    }
    // d has a value stored, no reference (`number`: one).
    void put(uint32_t d, bool number) {
        forget(d);
        Known& n = know(d);
        n.plain = true;
        n.number = number;
        keeps_ = true;
    }
    // d has what s has.
    void copyKnown(uint32_t d, uint32_t s) {
        if (d == s) return;
        forget(d);
        if (const Known* k = known(s)) {
            Known n = *k;
            n.reg = d;
            know(d) = n;
        }
    }
    // Where jumps go: nothing's known there.
    void findLeaders() {
        leader_.assign(ops_.size() + 1, 0);
        known_at_.assign(ops_.size() + 1, 0);
        const auto to = [&](uint32_t t) { if (t < leader_.size()) leader_[t] = 1; };
        for (const uint32_t pc : starts_) {
            const uint32_t* o = ops_.data() + pc;
            switch (static_cast<Opc>(o[0])) {
                case OpJump: to(o[1]); break;
                case OpJumpIfTrue: case OpJumpIfFalse: case OpJumpIfNullish: case OpJumpIfNotNullish:
                case OpJumpIfNotUndef: case OpJumpIfNull: case OpJumpIfNotNull: to(o[2]); break;
                case OpJRStrictEqT: case OpJRStrictEqF: case OpJRLtT: case OpJRLtF: case OpJRLeT: case OpJRLeF:
                case OpJRGtT: case OpJRGtF: case OpJRGeT: case OpJRGeF: case OpJIStrictEqT: case OpJIStrictEqF:
                case OpJILtT: case OpJILtF: case OpJILeT: case OpJILeF: case OpJIGtT: case OpJIGtF: case OpJIGeT: case OpJIGeF:
                    to(o[3]); break;
                case OpTakeItems: to(o[4]); break;
                case OpForInNext: case OpIterNext: to(o[3]); break;
                default: break;   // (the interpreter's own: they come in by an entry)
            }
        }
    }
    void arrive(uint32_t pc) {
        if (leader_[pc]) known_.clear();
        known_at_[pc] = !known_.empty();
        begin();
    }

    static int32_t reg(uint32_t i) { return static_cast<int32_t>(i * 8); }
    void exitTo(uint32_t pc) {
        a_.movImm32(RAX, pc);
        const size_t j = a_.jmp();
        a_.bind(j, epilogue_);
    }
    void guard(int cc) { exits_here_.push_back(a_.jcc(cc)); }
    void jumpTo(int cc, uint32_t target) { jumps_.emplace_back(a_.jcc(cc), target); }
    void jumpTo(uint32_t target) { jumps_.emplace_back(a_.jmp(), target); }

    // Register i as a number into xmm x (through gpr g), or out.
    void number(int x, int g, uint32_t i) {
        a_.load(g, RBX, reg(i));
        if (!isNumber(i)) {
            a_.cmp(g, R13);
            guard(AE);
        }
        a_.movqToX(x, g);
    }
    void immediate(int x, int32_t v) {
        a_.movImm(RCX, doubleBits(static_cast<double>(v)));
        a_.movqToX(x, RCX);
    }
    // The instruction by a helper (helpers_): out when it says it isn't its case.
    bool callOut(Helpers::Fn fn, uint32_t pc) {
        if (!fn) return false;
        calls_out_ = true;
        a_.load(RDI, R12, kFrameCtx);
        a_.movImm(RSI, reinterpret_cast<uint64_t>(ops_.data() + pc));
        a_.movImm(RAX, reinterpret_cast<uint64_t>(fn));
        a_.addImm8(RSP, -8);   // (the stack 16-aligned at the call)
        a_.callReg(RAX);
        a_.addImm8(RSP, 8);
        a_.testAl();
        guard(E);
        return true;
    }
    // A helper given the registers, not the context (none is needed: not a call out).
    void callRegs(Helpers::Fn fn, uint32_t pc) {
        a_.mov(RDI, RBX);
        a_.movImm(RSI, reinterpret_cast<uint64_t>(ops_.data() + pc));
        a_.movImm(RAX, reinterpret_cast<uint64_t>(fn));
        a_.addImm8(RSP, -8);   // (the stack 16-aligned at the call)
        a_.callReg(RAX);
        a_.addImm8(RSP, 8);
    }
    // Registers a and b both numbers: into xmm0 and xmm1; else the jumps added to `other`.
    void numbers(uint32_t a, uint32_t b, std::vector<size_t>& other) {
        a_.load(RAX, RBX, reg(a));
        if (!isNumber(a)) {
            a_.cmp(RAX, R13);
            other.push_back(a_.jcc(AE));
        }
        a_.load(RCX, RBX, reg(b));
        if (!isNumber(b)) {
            a_.cmp(RCX, R13);
            other.push_back(a_.jcc(AE));
        }
        a_.movqToX(XMM0, RAX);
        a_.movqToX(XMM1, RCX);
    }
    // rax and rcx, values whose bits differ, not both numbers: to `unequal` when one is no
    // string (nor BigInt), as then they can't be the same by ===.
    void eitherPlain(std::vector<size_t>& unequal) {
        a_.cmp(RAX, R14);
        unequal.push_back(a_.jcc(B));
        a_.cmp(RCX, R14);
        unequal.push_back(a_.jcc(B));
    }
    // Where an array's element is: rsi its elements, rcx its place there, rax the array.
    // Anything else (the jumps added to `slow`): the helper's.
    void element(uint32_t base, uint32_t key, std::vector<size_t>& slow) {
        a_.load(RAX, RBX, reg(base));
        a_.mov(RCX, RAX);
        a_.shift64Imm(5, RCX, 48);
        a_.cmp32Imm(RCX, kTagObject);
        slow.push_back(a_.jcc(NE));
        a_.shift64Imm(4, RAX, 16);
        a_.shift64Imm(5, RAX, 16);
        a_.cmpByte(RAX, layout_.cls, layout_.array);
        slow.push_back(a_.jcc(NE));
        wholeIndex(key, slow);
        a_.load(RSI, RAX, layout_.elements);
        a_.load(RDX, RAX, layout_.elements + 8);
        a_.sub64(RDX, RSI);
        a_.shift64Imm(5, RDX, 3);
        a_.cmp(RCX, RDX);   // (unsigned: a negative one is past the end too)
        slow.push_back(a_.jcc(AE));
    }
    // rcx = register key, a whole number.
    void wholeIndex(uint32_t key, std::vector<size_t>& slow) {
        exact(key);
        const Known* k = known(key);
        if (k && k->bits != 0) {
            a_.mov(RCX, k->g);
        } else {
            int x = XMM0;
            if (k && k->x >= 0) {
                x = k->x;
            } else if (isNumber(key)) {
                a_.loadX(XMM0, RBX, reg(key));
            } else {
                a_.load(RCX, RBX, reg(key));
                a_.cmp(RCX, R13);
                slow.push_back(a_.jcc(AE));
                a_.movqToX(XMM0, RCX);
            }
            a_.cvttsd2si64(RCX, x);
            a_.xorpd(XMM1, XMM1);
            a_.cvtsi2sd64(XMM1, RCX);
            a_.ucomisd(x, XMM1);   // (a whole number?)
            slow.push_back(a_.jcc(P));
            slow.push_back(a_.jcc(NE));
        }
    }
    void payload(int g) {
        a_.shift64Imm(4, g, 16);
        a_.shift64Imm(5, g, 16);
    }
    // Register d about to be written: the string it holds, if any, let go of (rdx used).
    // Its last holder: the helper's, to free it. The last thing that may be `slow`. (In
    // place, a callee's registers hold no strings: see inlineCall.)
    void dropRegister(uint32_t d, std::vector<size_t>& slow) {
        if (in_place_ || !layout_.strings) return plainRegister(d, slow);
        if (isPlain(d)) return;
        a_.load(RDX, RBX, reg(d));
        a_.cmp(RDX, R14);
        const size_t plain = a_.jcc(B);
        payload(RDX);
        a_.test64(RDX, RDX);
        const size_t none = a_.jcc(E);
        a_.cmpMem32Imm8(RDX, 0, 1);
        slow.push_back(a_.jcc(E));
        a_.subMem32Imm8(RDX, 0, 1);
        a_.bind(plain, a_.pos());
        a_.bind(none, a_.pos());
    }
    // rax, any value, into register d: a string's holders counted.
    void putValue(uint32_t d, std::vector<size_t>& slow) {
        if (in_place_ || !layout_.strings) {
            a_.cmp(RAX, R14);
            slow.push_back(a_.jcc(AE));
            plainRegister(d, slow);
            a_.store(RBX, reg(d), RAX);
            forget(d);
            return;
        }
        a_.cmpMem(RAX, RBX, reg(d));   // (there already, as it is each time round a loop)
        const size_t same = a_.jcc(E);
        dropRegister(d, slow);
        a_.cmp(RAX, R14);
        const size_t plain = a_.jcc(B);
        a_.mov(RDX, RAX);
        payload(RDX);
        a_.test64(RDX, RDX);
        const size_t none = a_.jcc(E);
        a_.addMem32Imm8(RDX, 0, 1);
        a_.bind(plain, a_.pos());
        a_.bind(none, a_.pos());
        a_.store(RBX, reg(d), RAX);
        a_.bind(same, a_.pos());
        forget(d);
    }
    // rcx, a count, into register d.
    void putCount(uint32_t d, std::vector<size_t>& slow) {
        dropRegister(d, slow);
        a_.xorpd(XMM0, XMM0);
        a_.cvtsi2sd64(XMM0, RCX);
        a_.storeX(RBX, reg(d), XMM0);
        forget(d);
    }
    // rcx = how long the string rax points to is. (rax kept.)
    void textLength(std::vector<size_t>& slow) {
        a_.test64(RAX, RAX);
        slow.push_back(a_.jcc(E));
        a_.load(RCX, RAX, layout_.text_base);
        a_.test64(RCX, RCX);
        const size_t part = a_.jcc(NE);
        a_.testByte(RAX, layout_.text, 1);   // (a u16string's first bit: its characters elsewhere)
        const size_t far = a_.jcc(NE);
        a_.load32(RCX, RAX, layout_.text);
        a_.alu32Imm(4, RCX, 0xFE);
        a_.shiftImm(5, RCX, 1);
        const size_t near = a_.jmp();
        a_.bind(far, a_.pos());
        a_.load(RCX, RAX, layout_.text + 8);
        const size_t done = a_.jmp();
        a_.bind(part, a_.pos());
        a_.load32(RCX, RAX, layout_.text_len);
        a_.bind(near, a_.pos());
        a_.bind(done, a_.pos());
    }
    // rsi = where the characters of the string rax points to are. (rax lost.)
    void textStart() {
        a_.load(RSI, RAX, layout_.text_base);
        a_.xor64(RDX, RDX);
        a_.test64(RSI, RSI);
        const size_t whole = a_.jcc(E);
        a_.load32(RDX, RAX, layout_.text_off);
        a_.mov(RAX, RSI);
        a_.bind(whole, a_.pos());
        a_.lea(RSI, RAX, layout_.text + 2);
        a_.testByte(RAX, layout_.text, 1);
        const size_t near = a_.jcc(E);
        a_.load(RSI, RAX, layout_.text + 16);
        a_.bind(near, a_.pos());
        a_.add64(RSI, RDX);
        a_.add64(RSI, RDX);
    }
    // s.charCodeAt(i), its own, at a whole number within the string (OpCall).
    bool charCodeAt(const uint32_t* o, uint32_t pc) {
        std::vector<size_t> slow;
        a_.load(RAX, RBX, reg(o[2]));
        a_.cmpMem(RAX, R12, kFrameCharCodeAt);
        slow.push_back(a_.jcc(NE));
        wholeIndex(o[4], slow);
        a_.mov(RDX, RCX);
        a_.load(RAX, RBX, reg(o[3]));
        a_.mov(RCX, RAX);
        a_.shift64Imm(5, RCX, 48);
        a_.cmp32Imm(RCX, kTagString);
        slow.push_back(a_.jcc(NE));
        payload(RAX);
        textLength(slow);
        a_.cmp(RDX, RCX);   // (unsigned: a negative one too)
        slow.push_back(a_.jcc(AE));
        a_.mov(RCX, RDX);
        textStart();
        a_.load16At(RCX, RSI, RCX);
        putCount(o[1], slow);
        return orOut(slow, helpers_.call, pc);
    }
    // What this instruction (a GetElem) leaves in d is next worked with as a number: guessed
    // to be one from here on. (Once it's kept being another thing, no more.)
    bool numberNext(uint32_t d, uint32_t pc) const {
        if (!facts_known_ || index_ + 1 >= starts_.size() || levelOf(pc) < 2) return false;
        Facts s = now_;
        transfer(ops_.data() + pc, s);
        if (d < s.size()) s[d] = kNumber;
        for (uint32_t i = index_ + 1, n = 1; i < starts_.size() && n < 24; ++i, ++n) {
            if (leader_[starts_[i]]) return false;
            const uint32_t* const o = ops_.data() + starts_[i];
            const Uses u = usesOf(o);
            if (u.any) return false;
            if (u.reads_it(d)) {
                const Opc k = static_cast<Opc>(o[0]);
                if (k == OpBAdd) return (s[o[2] == d ? o[3] : o[2]] & kNumber) == kNumber;
                if (k == OpAddInPlace) return (s[o[1] == d ? o[2] : o[1]] & kNumber) == kNumber;
                return (k >= OpBSub && k <= OpBUShr) || k == OpBDiv || k == OpBMod || (k >= OpISub && k <= OpIUShr) || k == OpIMod;
            }
            if (u.def == d || !u.on || u.to != kNoReg) return false;
            transfer(o, s);
        }
        return false;
    }
    // Register g mustn't hold a string or a hole. (`by`: a register to use.)
    void plainElement(int g, int by, std::vector<size_t>& slow) {
        a_.cmp(g, R14);
        slow.push_back(a_.jcc(AE));
        a_.movImm(by, kEmpty);
        a_.cmp(g, by);
        slow.push_back(a_.jcc(E));
    }
    void plainRegister(uint32_t d, std::vector<size_t>& slow) {
        if (isPlain(d)) return;
        a_.load(RDX, RBX, reg(d));
        a_.cmp(RDX, R14);
        slow.push_back(a_.jcc(AE));
    }
    // The rest of an instruction done here but where it isn't its simplest case: by the
    // helper, out of the way. (What's known after it is what holds either way: `fast`
    // paths that end so keep nothing new in machine registers.)
    bool orOut(const std::vector<size_t>& slow, Helpers::Fn fn, uint32_t pc) {
        if (!fn) return false;
        calls_out_ = true;
        Later& l = later_.emplace_back();
        l.pc = pc;
        l.slow = slow;
        l.fn = fn;
        l.back = a_.pos();
        l.after = known_;
        if (anyPending(before_)) l.before = before_;
        keeps_ = true;
        return true;
    }
    // OpCall with its callee's instructions in place (jit::Inline), while the function is
    // that one; otherwise, or where they stop, called (the call helper).
    bool inlineCall(const uint32_t* o, uint32_t pc, const Inline& in) {
        if (in.nregs == 0 || in.nregs > kInlineRegs || in.ops->size() > kInlineWords) return false;
        std::vector<size_t> slow;
        // The function: an object whose code is that function's.
        a_.load(RAX, RBX, reg(o[2]));
        a_.mov(RCX, RAX);
        a_.shift64Imm(5, RCX, 48);
        a_.cmp32Imm(RCX, kTagObject);
        slow.push_back(a_.jcc(NE));
        a_.shift64Imm(4, RAX, 16);
        a_.shift64Imm(5, RAX, 16);
        a_.load(R8, RAX, layout_.fn_code);
        a_.test64(R8, R8);
        slow.push_back(a_.jcc(E));
        a_.load(RAX, R8, layout_.code_info);
        a_.movImm(RCX, reinterpret_cast<uint64_t>(in.info));
        a_.cmp(RAX, RCX);
        slow.push_back(a_.jcc(NE));
        // Where the result goes mustn't hold a string to let go of.
        a_.load(RDX, RBX, reg(o[1]));
        a_.cmp(RDX, R14);
        slow.push_back(a_.jcc(AE));
        // Its registers on the stack (16-aligned for the register helpers' calls, as
        // they expect it on entry: 8 off), its arguments in them, the rest undefined.
        // (Then its closure and its `this`.)
        const int32_t room = static_cast<int32_t>(((in.nregs + 2) * 8 + 15) / 16 * 16 + 8);
        a_.push(RBX);
        a_.addImm32(RSP, -room);
        const uint32_t given = std::min(o[5], in.nparams);
        a_.movImm(RCX, kUndefined);
        for (uint32_t i = 0; i < in.nregs; ++i) {
            if (i < given) {
                a_.load(RAX, RBX, reg(o[4] + i));
                a_.store(RSP, reg(i), RAX);
            } else {
                a_.store(RSP, reg(i), RCX);
            }
        }
        a_.load(RAX, R8, layout_.code_closure);
        a_.store(RSP, reg(in.nregs), RAX);
        a_.load(RAX, RBX, reg(o[3]));
        a_.store(RSP, reg(in.nregs + 1), RAX);
        a_.mov(RBX, RSP);
        std::vector<size_t> bail, back;
        // Only the helpers given the registers: the rest work on the caller's (the frame's).
        Helpers given_registers;
        given_registers.strict_eq = helpers_.strict_eq;
        given_registers.loose_eq = helpers_.loose_eq;
        given_registers.same = helpers_.same;
        given_registers.truthy = helpers_.truthy;
        given_registers.has = helpers_.has;
        Compiler callee(in, given_registers, layout_, a_);
        if (!callee.body(bail, back)) return false;
        // Returned (rax): the caller's registers again, and the value in place unless it's
        // a string (which would need a count of its own: called instead).
        for (size_t j : back) a_.bind(j, a_.pos());
        a_.addImm32(RSP, room);
        a_.pop(RBX);
        a_.cmp(RAX, R14);
        slow.push_back(a_.jcc(AE));
        a_.store(RBX, reg(o[1]), RAX);
        const size_t done = a_.jmp();
        // Stopped on the way: back out of its registers, and called.
        for (size_t j : bail) a_.bind(j, a_.pos());
        a_.addImm32(RSP, room);
        a_.pop(RBX);
        for (size_t j : slow) a_.bind(j, a_.pos());
        if (!callOut(helpers_.call, pc)) return false;
        a_.bind(done, a_.pos());
        if (stats()) noteInlined();
        return true;
    }
    // OpCall straight into its callee's machine code (jit::Direct). What JitHelpers::lightCall
    // does, in the caller's own code: every check first (any that fails: the helper, nothing
    // done yet), then the depth, the closure as a root, the error's stack, the registers and
    // the callee's Frame and context on the stack; after a return all of it undone.
    // OpNew the same, with the new object as `this`, and as the result unless an object is returned.
    bool directCall(const uint32_t* o, uint32_t pc, const Direct& d) {
        const DirectLayout& x = layout_.direct;
        const bool make = o[0] == OpNew;
        const uint32_t first_arg = make ? o[3] : o[4], nargs = make ? o[4] : o[5];
        if (make && (!helpers_.make || !helpers_.made || d.arrow)) return false;
        if (!x.known || !helpers_.call || !helpers_.stopped || d.nregs == 0 || d.nregs > kDirectRegs) return false;
        const int32_t frame = reg(d.nregs), ctx = frame + x.ctx;
        // (8 off a multiple of 16, as the stack is here: aligned at the call.)
        const int32_t room = (frame + x.record + 15) / 16 * 16 + 8;
        std::vector<size_t> slow;
        // The function: r8 its FunctionData, r11 its VmCode, which has machine code to go into.
        a_.load(RAX, RBX, reg(o[2]));
        a_.mov(RCX, RAX);
        a_.shift64Imm(5, RCX, 48);
        a_.cmp32Imm(RCX, kTagObject);
        slow.push_back(a_.jcc(NE));
        a_.shift64Imm(4, RAX, 16);
        a_.shift64Imm(5, RAX, 16);
        a_.load(R8, RAX, layout_.fn_code);
        a_.test64(R8, R8);
        slow.push_back(a_.jcc(E));
        a_.load(RAX, R8, layout_.code_info);
        a_.movImm(RCX, reinterpret_cast<uint64_t>(d.info));
        a_.cmp(RAX, RCX);
        slow.push_back(a_.jcc(NE));
        a_.movImm(R11, reinterpret_cast<uint64_t>(d.code));
        a_.load(RAX, R11, x.code_fn);
        a_.test64(RAX, RAX);
        slow.push_back(a_.jcc(E));
        a_.load(RDX, R12, kFrameCtx);
        a_.load(R9, RDX, x.rt);
        // Its `this` (r10): an object, or none (sloppy code's: the global object).
        a_.movImm(RCX, kUndefined);
        if (d.arrow) {
            a_.mov(R10, RCX);
        } else if (!make) {
            a_.load(R10, RBX, reg(o[3]));
            a_.cmp(R10, RCX);
            const size_t none = a_.jcc(E);
            a_.mov(RCX, R10);
            a_.shift64Imm(5, RCX, 48);
            a_.cmp32Imm(RCX, kTagObject);
            slow.push_back(a_.jcc(NE));
            const size_t known = a_.jmp();
            a_.bind(none, a_.pos());
            if (!d.strict) a_.load(R10, RDX, x.global_value);
            a_.bind(known, a_.pos());
        }
        // A safe point now and then (the helper's), the depth, room on the stack and in the lists.
        a_.subMem32Imm8(R12, kFrameFuel, 1);
        slow.push_back(a_.jcc(LE));
        a_.load(RAX, R9, x.rt_depth);
        a_.cmp32Imm(RAX, x.max_depth);
        slow.push_back(a_.jcc(AE));
        a_.lea(RAX, RSP, -room - 256);
        a_.cmpMem(RAX, RDX, x.floor);
        slow.push_back(a_.jcc(B));
        a_.load(RSI, RDX, x.calls);
        a_.load(RAX, RSI, 8);
        a_.cmpMem(RAX, RSI, 16);
        slow.push_back(a_.jcc(E));
        a_.load(RCX, R9, x.rt_envs + 8);
        a_.cmpMem(RCX, R9, x.rt_envs + 16);
        slow.push_back(a_.jcc(E));
        // The new object (r10); what the helper may have changed is looked up again.
        if (make) {
            a_.mov(RDI, RDX);
            a_.mov(RSI, R11);
            a_.lea(RDX, RBX, reg(o[2]));
            a_.movImm(RAX, reinterpret_cast<uint64_t>(helpers_.made));
            a_.addImm8(RSP, -8);
            a_.callReg(RAX);
            a_.addImm8(RSP, 8);
            a_.test64(RAX, RAX);
            slow.push_back(a_.jcc(E));
            a_.mov(R10, RAX);
            a_.load(RAX, RBX, reg(o[2]));
            a_.shift64Imm(4, RAX, 16);
            a_.shift64Imm(5, RAX, 16);
            a_.load(R8, RAX, layout_.fn_code);
            a_.movImm(R11, reinterpret_cast<uint64_t>(d.code));
            a_.load(RDX, R12, kFrameCtx);
            a_.load(R9, RDX, x.rt);
            a_.load(RSI, RDX, x.calls);
            a_.load(RAX, RSI, 8);
            a_.load(RCX, R9, x.rt_envs + 8);
        }
        // From here on it's made. The closure (r8) a root; the call on the error's stack.
        a_.load(R8, R8, layout_.code_closure);
        a_.store(RCX, 0, R8);
        a_.addImm8(RCX, 8);
        a_.store(R9, x.rt_envs + 8, RCX);
        a_.load(RDI, RDX, x.site);
        const uint64_t site[] = {reinterpret_cast<uint64_t>(d.url), reinterpret_cast<uint64_t>(d.lines), d.line_offset};
        for (int32_t i = 0; i < 3; ++i) {
            a_.movImm(RCX, site[i]);
            a_.store(RAX, i * 8, RCX);
            a_.store(RDI, i * 8, RCX);
        }
        a_.movImm(RCX, reinterpret_cast<uint64_t>(d.name));
        a_.store(RAX, 24, RCX);
        a_.addImm8(RAX, 32);
        a_.store(RSI, 8, RAX);
        a_.load(RAX, R9, x.rt_depth);
        a_.addImm8(RAX, 1);
        a_.store(R9, x.rt_depth, RAX);
        // Its registers: the arguments (a string's one more holder), the rest undefined.
        a_.addImm32(RSP, -room);
        const uint32_t given = std::min({nargs, d.nparams, d.nregs});
        for (uint32_t i = 0; i < given; ++i) {
            a_.load(RAX, RBX, reg(first_arg + i));
            a_.cmp(RAX, R14);
            const size_t plain = a_.jcc(B);
            a_.mov(RCX, RAX);
            a_.shift64Imm(4, RCX, 16);
            a_.shift64Imm(5, RCX, 16);
            a_.addMem32Imm8(RCX, 0, 1);
            a_.bind(plain, a_.pos());
            a_.store(RSP, reg(i), RAX);
        }
        a_.movImm(RCX, kUndefined);
        for (uint32_t i = given; i < d.nregs; ++i) a_.store(RSP, reg(i), RCX);
        // Its Frame, then its context: the caller's but for what's its own.
        for (const int32_t f : {kFrameSteps, kFrameBudget, kFramePlaces, kFrameStringProto, kFrameCharCodeAt}) {
            a_.load(RAX, R12, f);
            a_.store(RSP, frame + f, RAX);
        }
        a_.storeImm32(RSP, frame + kFrameSite, 0xFFFFFFFFu);
        a_.load32(RAX, R12, kFrameFuel);
        a_.store32(RSP, frame + kFrameFuel, RAX);
        a_.lea(RAX, RSP, ctx);
        a_.store(RSP, frame + kFrameCtx, RAX);
        a_.store(RSP, frame + kFrameClosure, R8);
        for (const int32_t f : {x.in, x.global, x.plain_global, x.floor, x.global_value}) {
            a_.load(RAX, RDX, f);
            a_.store(RSP, ctx + f, RAX);
        }
        a_.store(RSP, ctx + x.rt, R9);
        a_.store(RSP, ctx + x.code, R11);
        a_.store(RSP, ctx + x.closure, R8);
        a_.store(RSP, ctx + x.site, RDI);
        a_.store(RSP, ctx + x.calls, RSI);
        a_.storeImm32(RSP, ctx + x.flags, d.arrow ? 0x000100u : 0x000001u);   // (this_known, arrow, thrown)
        a_.store(RSP, ctx + x.this_value, R10);
        a_.lea(RAX, RSP, 0);
        a_.store(RSP, frame + kFrameR, RAX);
        a_.store(RSP, ctx + x.r, RAX);
        a_.lea(RAX, RBX, reg(first_arg));
        a_.store(RSP, ctx + x.args, RAX);
        a_.movImm(RAX, nargs);
        a_.store(RSP, ctx + x.args + 8, RAX);
        a_.lea(RDI, RSP, frame);
        a_.store(RSP, ctx + x.frame, RDI);
        a_.load(RAX, R11, x.code_fn);
        a_.load(RSI, R11, x.code_at);
        a_.callReg(RAX);
        // Back (eax where it stopped): at a return, its value, taken out of its register.
        a_.cmpByte(RSP, ctx + x.flags + 2, 0);
        const size_t threw = a_.jcc(NE);
        a_.mov32(RAX, RAX);
        a_.shift64Imm(4, RAX, 2);
        a_.movImm(RCX, reinterpret_cast<uint64_t>(d.code));
        a_.load(RCX, RCX, x.code_ops);
        a_.add64(RCX, RAX);
        a_.load32(RDX, RCX, 0);
        a_.cmp32Imm(RDX, OpReturn);
        const size_t other = a_.jcc(NE);
        a_.load32(RDX, RCX, 4);
        a_.shift64Imm(4, RDX, 3);
        a_.lea(RSI, RSP, 0);
        a_.add64(RSI, RDX);
        a_.load(RAX, RSI, 0);
        size_t no_object = 0;
        if (make) {   // (left in its register, let go of with the others)
            a_.mov(RCX, RAX);
            a_.shift64Imm(5, RCX, 48);
            a_.cmp32Imm(RCX, kTagObject);
            no_object = a_.jcc(NE);
        }
        a_.movImm(RCX, kUndefined);
        a_.store(RSI, 0, RCX);
        const size_t have = a_.jmp();
        a_.bind(other, a_.pos());
        a_.cmp32Imm(RDX, OpReturnUndef);
        const size_t short_of = a_.jcc(NE);
        if (make) {
            a_.bind(no_object, a_.pos());
            a_.load(RAX, RSP, ctx + x.this_value);
        } else {
            a_.movImm(RAX, kUndefined);
        }
        a_.bind(have, a_.pos());
        a_.store(RSP, ctx + x.this_value, RAX);
        std::vector<size_t> counted;
        for (uint32_t i = 0; i < d.nregs; ++i) {
            a_.load(RDX, RSP, reg(i));
            a_.cmp(RDX, R14);
            counted.push_back(a_.jcc(AE));
        }
        const size_t released = a_.pos();
        a_.load(RDX, R12, kFrameCtx);
        a_.load(R9, RDX, x.rt);
        const auto less = [&](int base, int32_t at, int8_t by) {
            a_.load(RAX, base, at);
            a_.addImm8(RAX, static_cast<int8_t>(-by));
            a_.store(base, at, RAX);
        };
        less(R9, x.rt_depth, 1);
        less(R9, x.rt_envs + 8, 8);
        a_.load(RSI, RDX, x.calls);
        less(RSI, 8, 32);
        a_.load32(RAX, RSP, frame + kFrameFuel);
        a_.store32(R12, kFrameFuel, RAX);
        a_.load(RAX, RSP, ctx + x.this_value);
        a_.addImm32(RSP, room);
        a_.load(RDX, RBX, reg(o[1]));
        a_.cmp(RDX, R14);
        const size_t held = a_.jcc(AE);
        const size_t write = a_.pos();
        a_.store(RBX, reg(o[1]), RAX);
        std::vector<size_t> done{a_.jmp()};
        // A string in one of its registers; one where the result goes.
        for (const size_t j : counted) a_.bind(j, a_.pos());
        a_.lea(RDI, RSP, 0);
        a_.movImm(RSI, d.nregs);
        a_.movImm(RAX, reinterpret_cast<uint64_t>(&releaseRegisters));
        a_.callReg(RAX);
        a_.bind(a_.jmp(), released);
        a_.bind(held, a_.pos());
        a_.mov(RBP, RAX);
        a_.lea(RDI, RBX, reg(o[1]));
        a_.movImm(RAX, reinterpret_cast<uint64_t>(&releaseRegister));
        a_.addImm8(RSP, -8);
        a_.callReg(RAX);
        a_.addImm8(RSP, 8);
        a_.mov(RAX, RBP);
        a_.bind(a_.jmp(), write);
        // Short of a return: the rest of it by the interpreter.
        a_.bind(short_of, a_.pos());
        a_.shift64Imm(5, RAX, 2);
        a_.bind(threw, a_.pos());
        a_.mov32(RCX, RAX);
        a_.load(RDI, R12, kFrameCtx);
        a_.movImm(RSI, reinterpret_cast<uint64_t>(o));
        a_.lea(RDX, RSP, frame);
        a_.movImm(RAX, reinterpret_cast<uint64_t>(helpers_.stopped));
        a_.callReg(RAX);
        a_.addImm32(RSP, room);
        a_.testAl();
        guard(E);
        done.push_back(a_.jmp());
        for (const size_t j : slow) a_.bind(j, a_.pos());
        callOut(make ? helpers_.make : helpers_.call, pc);
        for (const size_t j : done) a_.bind(j, a_.pos());
        return true;
    }
    // x % n for a power of two (i % 4): a whole x, not negative, by its low bits; else the helper's.
    bool remainder(const uint32_t* o, uint32_t pc) {
        const int32_t n = static_cast<int32_t>(o[3]);
        if (n <= 0 || (n & (n - 1)) != 0 || !helpers_.imod) return callOut(helpers_.imod, pc);
        std::vector<size_t> slow;
        exact(o[2]);
        const Known* k = known(o[2]);
        if (k && k->bits != 0) {
            a_.mov(RCX, k->g);
        } else {
            a_.load(RAX, RBX, reg(o[2]));
            if (!isNumber(o[2])) {
                a_.cmp(RAX, R13);
                slow.push_back(a_.jcc(AE));
            }
            a_.movqToX(XMM0, RAX);
            a_.cvttsd2si64(RCX, XMM0);
            a_.xorpd(XMM1, XMM1);
            a_.cvtsi2sd64(XMM1, RCX);
            a_.movqFromX(RDX, XMM1);
            a_.cmp(RDX, RAX);   // (the same bits: whole, and not -0, whose remainder is -0)
            slow.push_back(a_.jcc(NE));
        }
        a_.test64(RCX, RCX);
        slow.push_back(a_.jcc(S));
        plainRegister(o[1], slow);
        a_.alu32Imm(4, RCX, static_cast<uint32_t>(n - 1));
        a_.xorpd(XMM0, XMM0);
        a_.cvtsi2sd64(XMM0, RCX);
        a_.storeX(RBX, reg(o[1]), XMM0);
        put(o[1], true);   // (the helper's is a number too)
        return orOut(slow, helpers_.imod, pc);
    }
    bool getElem(const uint32_t* o, uint32_t pc) {
        if (!layout_.known || !helpers_.get_elem) return callOut(helpers_.get_elem, pc);
        std::vector<size_t> slow;
        flush(o[2]);
        element(o[2], o[3], slow);
        a_.loadAt(RAX, RSI, RCX);
        const bool number = numberNext(o[1], pc);
        if (number) {   // (a hole and a string are no numbers)
            a_.cmp(RAX, R13);
            slow.push_back(a_.jcc(AE));
        } else {
            plainElement(RAX, RDX, slow);
        }
        plainRegister(o[1], slow);
        a_.store(RBX, reg(o[1]), RAX);
        forget(o[1]);
        if (number) {
            const int x = takeX();
            a_.movqToX(x, RAX);
            Known& n = know(o[1]);
            n.x = static_cast<int8_t>(x);
            n.number = n.plain = true;
        }
        if (!orOut(slow, helpers_.get_elem, pc)) return false;
        if (number) later_.back().number = o[1];
        return true;
    }
    bool setElem(const uint32_t* o, uint32_t pc) {
        if (!layout_.known || !helpers_.set_elem) return callOut(helpers_.set_elem, pc);
        std::vector<size_t> slow;
        flush(o[1]);
        flush(o[3]);
        element(o[1], o[2], slow);
        a_.cmpByte(RAX, layout_.extensible, 0);
        slow.push_back(a_.jcc(E));
        a_.loadAt(RAX, RSI, RCX);   // (what's there: not a string to let go of, nor a hole)
        plainElement(RAX, RDX, slow);
        a_.load(RAX, RBX, reg(o[3]));
        if (!isPlain(o[3])) {
            a_.cmp(RAX, R14);
            slow.push_back(a_.jcc(AE));
        }
        a_.storeAt(RSI, RCX, RAX);
        return orOut(slow, helpers_.set_elem, pc);
    }
    // A name's value, where load_free last found it; as a callee's, `self` undefined.
    bool loadFree(Helpers::Fn fn, uint32_t d, std::optional<uint32_t> self, uint32_t name, uint32_t pc) {
        if (in_place_ && (self || !layout_.known || !places_)) return false;
        if (!in_place_ && (!layout_.known || !places_ || !fn)) return callOut(fn, pc);
        std::vector<size_t> slow;
        a_.movImm(RSI, reinterpret_cast<uint64_t>(places_ + name));
        a_.load(RAX, RSI, offsetof(Place, closure));
        if (in_place_) a_.cmpMem(RAX, RBX, reg(in_place_->nregs));
        else a_.cmpMem(RAX, R12, kFrameClosure);
        slow.push_back(a_.jcc(NE));
        a_.load(RAX, RSI, offsetof(Place, gen));
        a_.load(RCX, R12, kFramePlaces);
        a_.cmpMem(RAX, RCX, 0);
        slow.push_back(a_.jcc(NE));
        a_.load(RSI, RSI, offsetof(Place, binding));
        a_.cmpByte(RSI, layout_.initialized, 0);
        slow.push_back(a_.jcc(E));
        a_.load(RAX, RSI, layout_.value);
        if (self) {
            a_.cmp(RAX, R14);
            slow.push_back(a_.jcc(AE));
            plainRegister(d, slow);
            plainRegister(*self, slow);
            a_.movImm(RCX, kUndefined);
            a_.store(RBX, reg(d), RAX);
            a_.store(RBX, reg(*self), RCX);
            forget(d);
            forget(*self);
        } else {
            putValue(d, slow);
        }
        if (in_place_) {
            keeps_ = true;
            exits_here_.insert(exits_here_.end(), slow.begin(), slow.end());
            return true;
        }
        return orOut(slow, fn, pc);
    }
    // A property by its cache, as cachedGet has it (not an accessor, nor a string: the
    // helper's); in place, what it can't do is the call's.
    bool getNamed(const uint32_t* o, uint32_t pc) {
        const bool known = layout_.props && caches_.get && o[3] < caches_.gets;
        if (!known) return in_place_ ? false : callOut(helpers_.get_named, pc);
        if (!in_place_ && !helpers_.get_named) return false;
        std::vector<size_t> slow, done;
        const bool length = o[3] < caches_.lengths.size() && caches_.lengths[o[3]];
        a_.load(RAX, RBX, reg(o[2]));
        a_.mov(RCX, RAX);
        a_.shift64Imm(5, RCX, 48);
        a_.cmp32Imm(RCX, kTagObject);
        if (layout_.strings) {
            const size_t object = a_.jcc(E);
            a_.cmp32Imm(RCX, kTagString);
            slow.push_back(a_.jcc(NE));
            size_t have = 0;
            if (length) {
                payload(RAX);
                textLength(slow);
                putCount(o[1], slow);
                done.push_back(a_.jmp());
            } else {   // (a method: String.prototype's, by the cache as an object's)
                a_.load(RAX, R12, kFrameStringProto);
                a_.test64(RAX, RAX);
                slow.push_back(a_.jcc(E));
                have = a_.jmp();
            }
            a_.bind(object, a_.pos());
            payload(RAX);
            if (!length) a_.bind(have, a_.pos());
        } else {
            slow.push_back(a_.jcc(NE));
            payload(RAX);
        }
        if (length) {   // (an array's is never a property)
            a_.cmpByte(RAX, layout_.cls, layout_.array);
            const size_t other = a_.jcc(NE);
            a_.load(RCX, RAX, layout_.elements + 8);
            a_.load(RSI, RAX, layout_.elements);
            a_.sub64(RCX, RSI);
            a_.shift64Imm(5, RCX, 3);
            putCount(o[1], slow);
            done.push_back(a_.jmp());
            a_.bind(other, a_.pos());
        }
        a_.movImm(RSI, reinterpret_cast<uint64_t>(static_cast<const char*>(caches_.get) + static_cast<size_t>(o[3]) * static_cast<size_t>(layout_.cache_size)));
        // Its shape, and nothing to be made later.
        const auto sameShape = [&](int32_t cache_field) {
            a_.load(RCX, RSI, cache_field);
            a_.test64(RCX, RCX);
            slow.push_back(a_.jcc(E));
            a_.cmpMem(RCX, RAX, layout_.obj_shape);
            slow.push_back(a_.jcc(NE));
            a_.load(RCX, RAX, layout_.obj_later);
            a_.test64(RCX, RCX);
            slow.push_back(a_.jcc(NE));
        };
        sameShape(layout_.cache_shape);
        // Up the chain as far as the cache says (two at most), each its shape.
        a_.load32(RDX, RSI, layout_.cache_depth);
        a_.cmp32Imm(RDX, 0);
        const size_t own = a_.jcc(E);
        a_.load(RAX, RAX, layout_.obj_proto);
        a_.test64(RAX, RAX);
        slow.push_back(a_.jcc(E));
        sameShape(layout_.cache_up1);
        a_.cmp32Imm(RDX, 1);
        const size_t first = a_.jcc(E);
        a_.cmp32Imm(RDX, 2);
        slow.push_back(a_.jcc(NE));
        a_.load(RAX, RAX, layout_.obj_proto);
        a_.test64(RAX, RAX);
        slow.push_back(a_.jcc(E));
        sameShape(layout_.cache_up2);
        a_.bind(own, a_.pos());
        a_.bind(first, a_.pos());
        // Its value at the slot: not an accessor's.
        a_.load32(RCX, RSI, layout_.cache_slot);
        a_.shift64Imm(4, RCX, 5);
        a_.load(RDX, RAX, layout_.obj_values);
        a_.add64(RDX, RCX);
        a_.testByte(RDX, static_cast<int32_t>(offsetof(Property, flags)), kAccessor);
        slow.push_back(a_.jcc(NE));
        a_.load(RAX, RDX, static_cast<int32_t>(offsetof(Property, value)));
        putValue(o[1], slow);
        for (const size_t j : done) a_.bind(j, a_.pos());
        if (in_place_) {
            keeps_ = true;
            exits_here_.insert(exits_here_.end(), slow.begin(), slow.end());
            return true;
        }
        return orOut(slow, helpers_.get_named, pc);
    }
    // typeof x === a name, by x's bits: a number below the tags, each other kind its tag; an
    // object a function or not by its class (a proxy: the helper's), unless it's
    // document.all (undefined). Symbols and BigInts: the helper's.
    bool typeIs(const uint32_t* o, uint32_t pc) {
        const uint32_t kind = o[3] & 7;
        const bool negated = (o[3] & 8) != 0;
        if (kind == 5 || kind == 6 || !layout_.known || layout_.obj_html_dda < 0) return in_place_ ? false : callOut(helpers_.type_is, pc);
        if (!in_place_ && !helpers_.type_is) return false;
        std::vector<size_t> slow, yes, no;
        plainDest(o[1]);
        a_.load(RAX, RBX, reg(o[2]));
        const auto tagIs = [&](uint32_t tag) {
            a_.mov(RCX, RAX);
            a_.shift64Imm(5, RCX, 48);
            a_.cmp32Imm(RCX, tag);
        };
        // An object's part: `callable` wanted or not.
        const auto object = [&](bool callable) {
            tagIs(kTagObject);
            no.push_back(a_.jcc(NE));
            payload(RAX);
            a_.cmpByte(RAX, layout_.obj_html_dda, 0);
            no.push_back(a_.jcc(NE));
            a_.cmpByte(RAX, layout_.cls, static_cast<uint8_t>(ObjectClass::Proxy));
            slow.push_back(a_.jcc(E));
            a_.cmpByte(RAX, layout_.cls, static_cast<uint8_t>(ObjectClass::Function));
            no.push_back(a_.jcc(callable ? NE : E));
        };
        switch (kind) {
            case 0: {   // undefined, or document.all
                a_.movImm(RCX, kUndefined);
                a_.cmp(RAX, RCX);
                yes.push_back(a_.jcc(E));
                tagIs(kTagObject);
                no.push_back(a_.jcc(NE));
                payload(RAX);
                a_.cmpByte(RAX, layout_.obj_html_dda, 0);
                no.push_back(a_.jcc(E));
                break;
            }
            case 1: {   // null, or an object that isn't a function
                a_.movImm(RCX, kNull);
                a_.cmp(RAX, RCX);
                yes.push_back(a_.jcc(E));
                object(false);
                break;
            }
            case 2: tagIs(static_cast<uint32_t>(kFalse >> 48)); no.push_back(a_.jcc(NE)); break;
            case 3: a_.cmp(RAX, R13); no.push_back(a_.jcc(AE)); break;
            case 4: tagIs(kTagString); no.push_back(a_.jcc(NE)); break;
            default: object(true); break;
        }
        for (const size_t j : yes) a_.bind(j, a_.pos());
        a_.movImm(RAX, negated ? kFalse : kTrue);
        const size_t done = a_.jmp();
        for (const size_t j : no) a_.bind(j, a_.pos());
        a_.movImm(RAX, negated ? kTrue : kFalse);
        a_.bind(done, a_.pos());
        a_.store(RBX, reg(o[1]), RAX);
        if (in_place_) {
            exits_here_.insert(exits_here_.end(), slow.begin(), slow.end());
            return true;
        }
        return orOut(slow, helpers_.type_is, pc);
    }
    // A property set by its cache, as the helper's first case has it: the object's shape
    // the cache's, the slot writable and no accessor's, and neither the value there nor
    // the new one a string (counted: the helper's). In place, what it can't do is the call's.
    bool setNamed(const uint32_t* o, uint32_t pc) {
        const bool known = layout_.props && caches_.set && o[2] >= caches_.set_first && o[2] - caches_.set_first < caches_.sets;
        if (!known) return in_place_ ? false : callOut(helpers_.set_named, pc);
        if (!in_place_ && !helpers_.set_named) return false;
        std::vector<size_t> slow;
        a_.load(RAX, RBX, reg(o[1]));
        a_.mov(RCX, RAX);
        a_.shift64Imm(5, RCX, 48);
        a_.cmp32Imm(RCX, kTagObject);
        slow.push_back(a_.jcc(NE));
        payload(RAX);
        a_.movImm(RSI, reinterpret_cast<uint64_t>(static_cast<const char*>(caches_.set) +
                                                  static_cast<size_t>(o[2] - caches_.set_first) * static_cast<size_t>(layout_.cache_size)));
        a_.load(RCX, RSI, layout_.cache_shape);
        a_.test64(RCX, RCX);
        slow.push_back(a_.jcc(E));
        a_.cmpMem(RCX, RAX, layout_.obj_shape);
        slow.push_back(a_.jcc(NE));
        a_.load(RCX, RAX, layout_.obj_later);
        a_.test64(RCX, RCX);
        slow.push_back(a_.jcc(NE));
        a_.load32(RCX, RSI, layout_.cache_slot);
        a_.shift64Imm(4, RCX, 5);
        a_.load(RDX, RAX, layout_.obj_values);
        a_.add64(RDX, RCX);
        a_.testByte(RDX, static_cast<int32_t>(offsetof(Property, flags)), kAccessor);
        slow.push_back(a_.jcc(NE));
        a_.testByte(RDX, static_cast<int32_t>(offsetof(Property, flags)), kWritable);
        slow.push_back(a_.jcc(E));
        a_.load(RCX, RDX, static_cast<int32_t>(offsetof(Property, value)));
        a_.cmp(RCX, R14);
        slow.push_back(a_.jcc(AE));
        a_.load(RAX, RBX, reg(o[3]));
        a_.cmp(RAX, R14);
        slow.push_back(a_.jcc(AE));
        a_.store(RDX, static_cast<int32_t>(offsetof(Property, value)), RAX);
        if (in_place_) {
            keeps_ = true;
            exits_here_.insert(exits_here_.end(), slow.begin(), slow.end());
            return true;
        }
        return orOut(slow, helpers_.set_named, pc);
    }
    // The register written mustn't hold a reference (a string's) to let go of.
    // (It does: let go of it, then the instruction again from its start.)
    void plainDest(uint32_t d) {
        a_.load(RDX, RBX, reg(d));
        a_.cmp(RDX, R14);
        releases_here_.emplace_back(a_.jcc(AE), d);
    }
    void storeDouble(uint32_t d, int x) {
        a_.ucomisd(x, x);
        a_.movqFromX(RAX, x);
        const size_t ok = a_.jcc(NP);
        a_.movImm(RAX, kNaN);
        a_.bind(ok, a_.pos());
        a_.store(RBX, reg(d), RAX);
    }
    // The flags' condition (and for == and !=, the parity a NaN sets) as a boolean in d.
    void storeFlag(uint32_t d, int cc) {
        a_.movImm(RAX, kFalse);   // (leaves the flags)
        if (cc == E) {
            a_.setcc(E, RAX);
            a_.setcc(NP, RCX);
            a_.andByte(RAX, RCX);
        } else if (cc == NE) {
            a_.setcc(NE, RAX);
            a_.setcc(P, RCX);
            a_.orByte(RAX, RCX);
        } else {
            a_.setcc(cc, RAX);
        }
        a_.store(RBX, reg(d), RAX);
    }
    // x OP y compared (xmm0, xmm1): the condition that's true when it holds.
    int compare(Opc kind) {
        switch (kind) {
            case OpBLt: a_.ucomisd(XMM1, XMM0); return A;
            case OpBLe: a_.ucomisd(XMM1, XMM0); return AE;
            case OpBGt: a_.ucomisd(XMM0, XMM1); return A;
            case OpBGe: a_.ucomisd(XMM0, XMM1); return AE;
            case OpBStrictEq: case OpBEq: a_.ucomisd(XMM0, XMM1); return E;
            default: a_.ucomisd(XMM0, XMM1); return NE;
        }
    }
    static int negate(int cc) {
        switch (cc) {
            case A: return BE;
            case AE: return B;
            default: return cc ^ 1;
        }
    }
    // A conditional jump on x OP y: to t when it's `when`. (== and != mind the NaN.)
    void jumpOn(Opc kind, bool when, uint32_t t) {
        const int cc = compare(kind);
        const bool eq = kind == OpBStrictEq;
        if (eq) {
            if (when) {
                const size_t nan = a_.jcc(P);
                jumpTo(E, t);
                a_.bind(nan, a_.pos());
            } else {
                jumpTo(P, t);
                jumpTo(NE, t);
            }
            return;
        }
        jumpTo(when ? cc : negate(cc), t);
    }

    // An instruction whose fast path kept saying no (avoided): by a helper that takes what
    // that path didn't, where there is one. Else left to the interpreter, and the function
    // with it: every call of it through runVm (a page's small helpers, `t + ""` in each).
    bool otherwise(uint32_t pc) {
        if (in_place_) return false;
        switch (static_cast<Opc>(ops_[pc])) {
            case OpGetNamed: case OpSetNamed: case OpGetElem: case OpSetElem: case OpLoadFree: case OpLoadCallee: case OpBAdd: case OpBEq: case OpBNe:
                return callOut(helpers_.wholly, pc);
            case OpAddInPlace: return callOut(helpers_.add_in_place, pc);
            default: return false;
        }
    }
    // The statements after this one till the code may go two ways.
    uint32_t sites_left_ = 0;
    uint32_t sitesAhead() const {
        uint32_t n = 0;
        for (size_t i = index_ + 1; i < starts_.size() && n < 200; ++i) {
            const uint32_t* const o = ops_.data() + starts_[i];
            if (leader_[starts_[i]] || !goesOn(o) || goesTo(o) != kNoReg) break;
            if (o[0] == OpSite) ++n;
        }
        return n;
    }
    bool op(uint32_t pc) {
        const uint32_t* o = ops_.data() + pc;
        switch (static_cast<Opc>(o[0])) {
            case OpSite: {
                // Those of a stretch straight on are counted at its first. Where that would
                // go past a 16384th, the interpreter counts by one: it looks there whether
                // the script's run too long, and the time.
                if (sites_left_ > 0) {
                    --sites_left_;
                } else {
                    const uint32_t n = 1 + (sites_left_ = sitesAhead());
                    a_.load(RAX, R12, kFrameSteps);
                    a_.load(RCX, RAX, 0);
                    a_.addImm32(RCX, static_cast<int32_t>(n));
                    a_.mov32(RDX, RCX);
                    a_.alu32Imm(4, RDX, 0x3FFF);
                    a_.cmp32Imm(RDX, n);
                    guard(B);
                    a_.store(RAX, 0, RCX);
                }
                a_.storeImm32(R12, kFrameSite, pc);
                keeps_ = true;
                return true;
            }
            // On, as a `finally` come to from above it ends; a return or a throw that waited for
            // it, or a jump out: the interpreter's.
            case OpEndFinally:
                if (in_place_) return false;
                a_.load(RAX, RBX, reg(o[1]));
                a_.test64(RAX, RAX);   // (kFinNormal's bits: 0.0)
                guard(NE);
                return true;
            case OpLoop:
                a_.subMem32Imm8(R12, kFrameFuel, 1);
                guard(LE);
                return true;
            case OpUndef: case OpNull: case OpTrue: case OpFalse: case OpEmpty: case OpInt: {
                destination(o[1]);
                uint64_t v = kUndefined;
                switch (static_cast<Opc>(o[0])) {
                    case OpNull: v = kNull; break;
                    case OpTrue: v = kTrue; break;
                    case OpFalse: v = kFalse; break;
                    case OpEmpty: v = kEmpty; break;
                    case OpInt: v = doubleBits(static_cast<double>(o[2])); break;
                    default: break;
                }
                // (A `let` with its value given next is never seen in its dead zone.)
                if (!in_place_ && !wanted(o[1], index_ + 1)) return put(o[1], false), true;
                a_.movImm(RAX, v);
                a_.store(RBX, reg(o[1]), RAX);
                put(o[1], o[0] == OpInt);
                return true;
            }
            case OpConst: {
                // A number, or anything else held without a count (the code's constants
                // keep it alive); a string is the interpreter's.
                if (o[2] >= consts_.size()) return false;
                if (consts_[o[2]] >= kCounted) {
                    // A string: a reference taken, by a helper; unless the register holds
                    // that one already, as it does each time round a loop (x === 'a'
                    // there was a call per turn, most of the loop's time).
                    if (!helpers_.constant) return false;
                    a_.movImm(RSI, consts_[o[2]]);
                    a_.load(RDX, RBX, reg(o[1]));
                    a_.cmp(RDX, RSI);
                    const size_t held = a_.jcc(E);
                    a_.lea(RDI, RBX, reg(o[1]));
                    a_.movImm(RAX, reinterpret_cast<uint64_t>(helpers_.constant));
                    a_.addImm8(RSP, -8);
                    a_.callReg(RAX);
                    a_.addImm8(RSP, 8);
                    a_.bind(held, a_.pos());
                    return true;
                }
                destination(o[1]);
                a_.movImm(RAX, consts_[o[2]]);
                a_.store(RBX, reg(o[1]), RAX);
                put(o[1], consts_[o[2]] < kTagBase);
                return true;
            }
            case OpToNumeric: case OpPlus: {
                const int x = numberIn(o[2]);
                destination(o[1]);
                a_.storeX(RBX, reg(o[1]), x);
                if (o[1] != o[2]) {
                    copyKnown(o[1], o[2]);
                    know(o[1]).pending = false;
                }
                keeps_ = true;
                return true;
            }
            case OpNeg: {
                number(XMM0, RAX, o[2]);
                destination(o[1]);
                a_.movImm(RCX, 0x8000000000000000ull);
                a_.xor64(RAX, RCX);   // the sign flipped (0 to -0, as it should)
                a_.movqToX(XMM0, RAX);
                storeDouble(o[1], XMM0);
                return true;
            }
            case OpBitNot: {
                const int g = intIn(o[2]);
                destination(o[1]);
                a_.mov32(RAX, g);
                a_.alu32Imm(6, RAX, 0xFFFFFFFFu);
                putInt32(o[1], false);
                keeps_ = true;
                return true;
            }
            case OpAddInPlace: {
                keeps_ = true;
                if (wholeSum(o[1], o[1], o[2], false)) return true;
                const int x = numberIn(o[1]), y = numberIn(o[2]);
                a_.movapd(XMM0, x);
                a_.sd(0x58, XMM0, y);
                putDouble(o[1], finite(o[1]) || finite(o[2]));
                return true;
            }
            case OpGetElem: return getElem(o, pc);
            case OpSetElem: return setElem(o, pc);
            case OpLoadFree: return loadFree(helpers_.load_free, o[1], std::nullopt, o[2], pc);
            case OpStoreFree: return callOut(helpers_.store_free, pc);
            case OpAppendFree: return callOut(helpers_.append_free, pc);
            case OpBMod: return callOut(helpers_.mod, pc);
            case OpIMod: return remainder(o, pc);
            case OpGetNamed: return getNamed(o, pc);
            case OpSetNamed: return setNamed(o, pc);
            case OpLoadCap: return callOut(helpers_.load_cap, pc);
            case OpStoreCap: return callOut(helpers_.store_cap, pc);
            case OpInitCap: return callOut(helpers_.init_cap, pc);
            case OpCall: {
                const Inline* in = pc < inlines_.size() ? inlines_[pc] : nullptr;
                if (in && layout_.calls && helpers_.call) {
                    const size_t mark = a_.pos();
                    if (inlineCall(o, pc, *in)) return true;
                    a_.b.resize(mark);   // (it couldn't be: called)
                    exits_here_.clear();
                    releases_here_.clear();
                }
                if (!in_place_)
                    for (const Direct& d : caches_.direct)
                        if (d.pc == pc) {
                            if (directCall(o, pc, d)) return true;
                            break;
                        }
                if (!in_place_ && layout_.strings && helpers_.call && o[5] == 1 &&
                    std::binary_search(caches_.char_code_at.begin(), caches_.char_code_at.end(), pc))
                    return charCodeAt(o, pc);
                return callOut(helpers_.call, pc);
            }
            case OpNew:
                if (!in_place_)
                    for (const Direct& d : caches_.direct)
                        if (d.pc == pc) {
                            if (directCall(o, pc, d)) return true;
                            break;
                        }
                return callOut(helpers_.make, pc);
            case OpClosure: return callOut(helpers_.closure, pc);
            case OpNewObject: return callOut(helpers_.new_object, pc);
            case OpDefineNamed: return callOut(helpers_.define_named, pc);
            case OpNewArray: return callOut(helpers_.new_array, pc);
            case OpArrayNew: return callOut(helpers_.array_new, pc);
            case OpArrayPush: return callOut(helpers_.array_push, pc);
            case OpArrayHole: return callOut(helpers_.array_hole, pc);
            case OpArgLen: return callOut(helpers_.arg_len, pc);
            case OpArgElem: return callOut(helpers_.arg_elem, pc);
            case OpLoadCallee: return loadFree(helpers_.load_callee, o[1], o[2], o[3], pc);
            case OpLoadThis: {
                if (!in_place_) {
                    const DirectLayout& x = layout_.direct;
                    if (!x.known || !helpers_.load_this) return callOut(helpers_.load_this, pc);
                    // The context's, once it's known (a string's the helper's: one more holder).
                    std::vector<size_t> slow;
                    a_.load(RDX, R12, kFrameCtx);
                    a_.cmpByte(RDX, x.flags, 0);
                    slow.push_back(a_.jcc(E));
                    a_.load(RAX, RDX, x.this_value);
                    a_.cmp(RAX, R14);
                    slow.push_back(a_.jcc(AE));
                    plainRegister(o[1], slow);
                    a_.store(RBX, reg(o[1]), RAX);
                    forget(o[1]);
                    return orOut(slow, helpers_.load_this, pc);
                }
                // The call's, if it's an object (as it is to any function): else the call's.
                if (in_place_->arrow) return false;
                a_.load(RAX, RBX, reg(in_place_->nregs + 1));
                a_.mov(RCX, RAX);
                a_.shift64Imm(5, RCX, 48);
                a_.cmp32Imm(RCX, kTagObject);
                guard(NE);
                destination(o[1]);
                a_.store(RBX, reg(o[1]), RAX);
                return true;
            }
            case OpTypeof: return callOut(helpers_.type_of, pc);
            case OpTypeIs: return typeIs(o, pc);
            case OpForInPrep: return in_place_ ? false : callOut(helpers_.for_in_prep, pc);
            // for-of over an array read directly (vm.cc's IterRec::array), nothing else set
            // in its record: at its end on to where the loop ends, else its next item (the
            // helper's). Any other iterator: the interpreter's.
            case OpIterGet: return in_place_ ? false : callOut(helpers_.iter_get, pc);
            case OpIterNext: case OpIterClose: case OpIterCloseFin: {
                if (in_place_ || !layout_.known || layout_.obj_cursor < 0 || layout_.obj_target < 0 || layout_.obj_iter_kind < 0 || !helpers_.iter_next) return false;
                a_.load(RAX, RBX, reg(o[1]));
                payload(RAX);
                a_.load(RDX, RAX, layout_.obj_target);
                a_.test64(RDX, RDX);
                guard(E);
                if (o[0] != OpIterNext) return true;   // (an array's has nothing to close)
                a_.cmpByte(RAX, layout_.obj_iter_kind, 0);
                guard(NE);
                a_.load(RCX, RDX, layout_.elements + 8);
                a_.load(RSI, RDX, layout_.elements);
                a_.sub64(RCX, RSI);
                a_.shift64Imm(5, RCX, 3);
                a_.cmpMem(RCX, RAX, layout_.obj_cursor);
                jumpTo(BE, o[3]);
                return callOut(helpers_.iter_next, pc);
            }
            case OpForInNext: {
                // Its names all taken: on to where the loop ends. Else the next, by the helper.
                if (in_place_ || !layout_.known || layout_.obj_cursor < 0 || !helpers_.for_in_next) return false;
                a_.load(RAX, RBX, reg(o[1]));
                payload(RAX);
                a_.load(RCX, RAX, layout_.elements + 8);
                a_.load(RSI, RAX, layout_.elements);
                a_.sub64(RCX, RSI);
                a_.shift64Imm(5, RCX, 3);
                a_.cmpMem(RCX, RAX, layout_.obj_cursor);
                jumpTo(BE, o[3]);
                return callOut(helpers_.for_in_next, pc);
            }
            case OpNot: return callOut(helpers_.logical_not, pc);
            case OpTemplate: return callOut(helpers_.text, pc);
            case OpObjSpread: return callOut(helpers_.obj_spread, pc);
            case OpTakeItems: return callOut(helpers_.take_items, pc);   // (not a plain array: out, and the interpreter jumps)
            case OpMov: case OpLoadLex: {
                if (const Known* k = known(o[2]); k && k->pending) {   // (nothing to move yet)
                    if (o[1] != o[2]) {
                        destination(o[1]);
                        copyKnown(o[1], o[2]);
                    }
                    keeps_ = true;
                    return true;
                }
                // A string's (counted): moved by the helper; else here.
                const bool plain = isPlain(o[2]);
                a_.load(RAX, RBX, reg(o[2]));
                if (!plain) a_.cmp(RAX, R14);
                const bool moved = !plain && helpers_.mov;   // (a string's there: not a variable before its `let`)
                size_t counted = 0;
                if (moved) counted = a_.jcc(AE);
                else if (!plain) guard(AE);
                if (o[0] == OpLoadLex && !isNumber(o[2])) {
                    a_.movImm(RCX, kEmpty);
                    a_.cmp(RAX, RCX);
                    guard(E);
                }
                destination(o[1]);
                a_.store(RBX, reg(o[1]), RAX);
                copyKnown(o[1], o[2]);
                keeps_ = true;
                if (moved) {
                    forget(o[1]);
                    if (!orOut({counted}, helpers_.mov, pc)) return false;
                    later_.back().same_a = o[2];
                    later_.back().same_b = o[1];
                } else if (!plain) {
                    know(o[2]).plain = true;
                    know(o[1]).plain = true;
                }
                return true;
            }
            case OpJump: jumpTo(o[1]); return true;
            case OpBin: {
                // Of what the interpreter's binaryOp does, `in` by a helper given the registers.
                if (o[4] == static_cast<uint32_t>(Op::InstanceOf) && !in_place_) return callOut(helpers_.instance_of, pc);
                if (o[4] != static_cast<uint32_t>(Op::In) || !helpers_.has) return false;
                destination(o[1]);   // (the helper writes it as a Value would)
                callRegs(helpers_.has, pc);
                a_.testAl();
                guard(E);
                return true;
            }
            case OpJumpIfNullish: case OpJumpIfNotNullish: case OpJumpIfNull: case OpJumpIfNotNull: case OpJumpIfNotUndef: {
                const Opc k = static_cast<Opc>(o[0]);
                a_.load(RAX, RBX, reg(o[1]));
                if (k == OpJumpIfNullish || k == OpJumpIfNotNullish) {
                    // (undefined's and null's tags differ in that bit alone)
                    a_.movImm(RCX, 1ull << 48);
                    a_.alu64Or(RAX, RCX);
                    a_.movImm(RCX, kNull);
                } else {
                    a_.movImm(RCX, k == OpJumpIfNotUndef ? kUndefined : kNull);
                }
                a_.cmp(RAX, RCX);
                jumpTo(k == OpJumpIfNullish || k == OpJumpIfNull ? E : NE, o[2]);
                return true;
            }
            case OpJumpIfTrue: case OpJumpIfFalse: {
                const bool on_true = o[0] == OpJumpIfTrue;
                a_.load(RAX, RBX, reg(o[1]));
                a_.cmp(RAX, R13);
                const size_t not_number = a_.jcc(AE);
                a_.movqToX(XMM0, RAX);
                a_.xorpd(XMM1, XMM1);
                a_.ucomisd(XMM0, XMM1);   // 0, -0 and NaN set ZF: false
                jumpTo(on_true ? NE : E, o[2]);
                jumpTo(pc + 3);
                a_.bind(not_number, a_.pos());
                const std::pair<uint64_t, bool> known[] = {{kTrue, true}, {kFalse, false}, {kUndefined, false}, {kNull, false}};
                for (const auto& [bits, truthy] : known) {
                    a_.movImm(RCX, bits);
                    a_.cmp(RAX, RCX);
                    if (truthy == on_true) jumpTo(E, o[2]);
                    else jumpTo(E, pc + 3);
                }
                // An object: true, but for document.all.
                if (layout_.obj_html_dda >= 0) {
                    a_.mov(RCX, RAX);
                    a_.shift64Imm(5, RCX, 48);
                    a_.cmp32Imm(RCX, kTagObject);
                    const size_t not_object = a_.jcc(NE);
                    a_.shift64Imm(4, RAX, 16);
                    a_.shift64Imm(5, RAX, 16);
                    a_.cmpByte(RAX, layout_.obj_html_dda, 0);
                    jumpTo(on_true ? E : NE, o[2]);
                    jumpTo(pc + 3);
                    a_.bind(not_object, a_.pos());
                }
                // Anything else (a string, a symbol, a BigInt): by the helper.
                if (!helpers_.truthy) {
                    exits_here_.push_back(a_.jmp());
                    return true;
                }
                callRegs(helpers_.truthy, pc);
                a_.testAl();
                jumpTo(on_true ? NE : E, o[2]);
                jumpTo(pc + 3);
                return true;
            }
            case OpBAdd: case OpBSub: case OpBMul: case OpBDiv: {
                keeps_ = true;
                if ((o[0] == OpBAdd || o[0] == OpBSub) && wholeSum(o[1], o[2], o[3], o[0] == OpBSub)) return true;
                const int x = numberIn(o[2]), y = numberIn(o[3]);
                destination(o[1]);
                a_.movapd(XMM0, x);
                const uint8_t code = o[0] == OpBAdd ? 0x58 : o[0] == OpBSub ? 0x5C : o[0] == OpBMul ? 0x59 : 0x5E;
                a_.sd(code, XMM0, y);
                putDouble(o[1], (o[0] == OpBAdd || o[0] == OpBSub) && (finite(o[2]) || finite(o[3])));
                return true;
            }
            case OpIAdd: case OpISub: {
                keeps_ = true;
                const int32_t imm = static_cast<int32_t>(o[3]);
                if (nextAPlace(o[1])) makeWhole(o[2]);
                if (imm != std::numeric_limits<int32_t>::min() && wholeSum(o[1], o[2], o[0] == OpIAdd ? imm : -imm)) return true;
                const int x = numberIn(o[2]);
                destination(o[1]);
                a_.movapd(XMM0, x);
                immediate(XMM1, imm);
                a_.sd(o[0] == OpIAdd ? 0x58 : 0x5C, XMM0, XMM1);
                putDouble(o[1], true);
                return true;
            }
            case OpInc: case OpDec: {
                keeps_ = true;
                if (wholeSum(o[1], o[2], o[0] == OpInc ? 1 : -1)) return true;
                const int x = numberIn(o[2]);
                destination(o[1]);
                a_.movapd(XMM0, x);
                immediate(XMM1, 1);
                a_.sd(o[0] == OpInc ? 0x58 : 0x5C, XMM0, XMM1);
                putDouble(o[1], true);
                return true;
            }
            case OpBStrictEq: case OpBStrictNe: case OpBEq: case OpBNe: {
                // Numbers here; anything else by a helper (== where a side would be
                // converted: the interpreter's).
                const bool strict = o[0] == OpBStrictEq || o[0] == OpBStrictNe;
                Helpers::Fn fn = strict ? helpers_.strict_eq : helpers_.loose_eq;
                if (!fn) return false;
                // (Before either way: the helper writes it as a Value would, letting go of
                // a string there, which in a call done in place isn't held.)
                destination(o[1]);
                std::vector<size_t> other;
                numbers(o[2], o[3], other);
                storeFlag(o[1], compare(static_cast<Opc>(o[0])));
                const size_t done = a_.jmp();
                for (size_t j : other) a_.bind(j, a_.pos());
                // Not both numbers, and the same bits: the same string, object or the
                // like, equal either way (NaN is a number), without the helper.
                a_.load(RAX, RBX, reg(o[2]));
                a_.load(RCX, RBX, reg(o[3]));
                a_.cmp(RAX, RCX);
                const size_t differ = a_.jcc(NE);
                a_.movImm(RAX, o[0] == OpBStrictEq || o[0] == OpBEq ? kTrue : kFalse);
                a_.store(RBX, reg(o[1]), RAX);
                const size_t same_done = a_.jmp();
                a_.bind(differ, a_.pos());
                size_t unequal_done = 0;
                if (strict) {
                    std::vector<size_t> unequal, counted;
                    eitherPlain(unequal);
                    counted.push_back(a_.jmp());
                    for (size_t j : unequal) a_.bind(j, a_.pos());
                    a_.movImm(RAX, o[0] == OpBStrictEq ? kFalse : kTrue);
                    a_.store(RBX, reg(o[1]), RAX);
                    unequal_done = a_.jmp();
                    a_.bind(counted[0], a_.pos());
                }
                callRegs(fn, pc);
                if (!strict) {
                    a_.testAl();
                    guard(E);
                }
                if (strict) a_.bind(unequal_done, a_.pos());
                a_.bind(done, a_.pos());
                a_.bind(same_done, a_.pos());
                return true;
            }
            case OpBLt: case OpBGt: case OpBLe: case OpBGe: {
                destination(o[1]);
                std::vector<size_t> other;
                numbers(o[2], o[3], other);
                storeFlag(o[1], compare(static_cast<Opc>(o[0])));
                if (!helpers_.text_order) {
                    exits_here_.insert(exits_here_.end(), other.begin(), other.end());
                    return true;
                }
                const size_t done = a_.jmp();
                for (size_t j : other) a_.bind(j, a_.pos());
                callRegs(helpers_.text_order, pc);
                a_.testAl();
                guard(E);
                a_.bind(done, a_.pos());
                return true;
            }
            case OpILt: case OpIGt: case OpILe: case OpIGe: {
                number(XMM0, RAX, o[2]);
                destination(o[1]);
                immediate(XMM1, static_cast<int32_t>(o[3]));
                const Opc as = o[0] == OpILt ? OpBLt : o[0] == OpIGt ? OpBGt : o[0] == OpILe ? OpBLe : OpBGe;
                storeFlag(o[1], compare(as));
                return true;
            }
            case OpIStrictEq: case OpIStrictNe: {
                destination(o[1]);
                const bool eq = o[0] == OpIStrictEq;
                a_.load(RAX, RBX, reg(o[2]));
                a_.cmp(RAX, R13);
                const size_t not_number = a_.jcc(AE);
                a_.movqToX(XMM0, RAX);
                immediate(XMM1, static_cast<int32_t>(o[3]));
                storeFlag(o[1], compare(eq ? OpBStrictEq : OpBStrictNe));
                const size_t done = a_.jmp();
                a_.bind(not_number, a_.pos());
                a_.movImm(RAX, eq ? kFalse : kTrue);
                a_.store(RBX, reg(o[1]), RAX);
                a_.bind(done, a_.pos());
                return true;
            }
            case OpBBitAnd: case OpBBitOr: case OpBBitXor: case OpBShl: case OpBShr: case OpBUShr: {
                const int ga = intIn(o[2]), gb = intIn(o[3]);
                destination(o[1]);
                a_.mov32(RAX, ga);
                if (o[0] == OpBShl || o[0] == OpBShr || o[0] == OpBUShr) a_.mov32(RCX, gb);
                switch (static_cast<Opc>(o[0])) {
                    case OpBBitAnd: a_.alu32(0x21, RAX, gb); break;
                    case OpBBitOr: a_.alu32(0x09, RAX, gb); break;
                    case OpBBitXor: a_.alu32(0x31, RAX, gb); break;
                    case OpBShl: a_.shiftCl(4, RAX); break;
                    case OpBShr: a_.shiftCl(7, RAX); break;
                    default: a_.shiftCl(5, RAX); break;
                }
                putInt32(o[1], o[0] == OpBUShr);
                keeps_ = true;
                return true;
            }
            case OpIBitAnd: case OpIBitOr: case OpIBitXor: case OpIShl: case OpIShr: case OpIUShr: {
                const int g = intIn(o[2]);
                destination(o[1]);
                a_.mov32(RAX, g);
                const uint32_t imm = o[3];
                switch (static_cast<Opc>(o[0])) {
                    case OpIBitAnd: a_.alu32Imm(4, RAX, imm); break;
                    case OpIBitOr: if (imm != 0) a_.alu32Imm(1, RAX, imm); break;
                    case OpIBitXor: a_.alu32Imm(6, RAX, imm); break;
                    case OpIShl: a_.shiftImm(4, RAX, static_cast<uint8_t>(imm & 31)); break;
                    case OpIShr: a_.shiftImm(7, RAX, static_cast<uint8_t>(imm & 31)); break;
                    default: a_.shiftImm(5, RAX, static_cast<uint8_t>(imm & 31)); break;
                }
                putInt32(o[1], o[0] == OpIUShr);
                keeps_ = true;
                return true;
            }
            case OpJRStrictEqT: case OpJRStrictEqF: {
                if (!helpers_.same) return false;
                const bool when = o[0] == OpJRStrictEqT;
                std::vector<size_t> other;
                numbers(o[1], o[2], other);
                jumpOn(OpBStrictEq, when, o[3]);
                const size_t done = a_.jmp();
                for (size_t j : other) a_.bind(j, a_.pos());
                // The same bits, not both numbers: the same string or object, equal.
                a_.load(RAX, RBX, reg(o[1]));
                a_.load(RCX, RBX, reg(o[2]));
                a_.cmp(RAX, RCX);
                const size_t differ = a_.jcc(NE);
                if (when) jumpTo(o[3]);
                const size_t same_done = a_.jmp();
                a_.bind(differ, a_.pos());
                std::vector<size_t> unequal;
                eitherPlain(unequal);
                callRegs(helpers_.same, pc);
                a_.testAl();
                jumpTo(when ? NE : E, o[3]);
                const size_t asked = a_.jmp();
                for (size_t j : unequal) a_.bind(j, a_.pos());
                if (!when) jumpTo(o[3]);
                a_.bind(asked, a_.pos());
                a_.bind(done, a_.pos());
                a_.bind(same_done, a_.pos());
                return true;
            }
            case OpJRLtT: case OpJRLtF: case OpJRLeT: case OpJRLeF: case OpJRGtT: case OpJRGtF: case OpJRGeT: case OpJRGeF: {
                keeps_ = true;
                a_.movapd(XMM0, numberIn(o[1]));
                a_.movapd(XMM1, numberIn(o[2]));
                const Opc k = static_cast<Opc>(o[0]);
                const Opc as = k <= OpJRStrictEqF ? OpBStrictEq : k <= OpJRLtF ? OpBLt : k <= OpJRLeF ? OpBLe : k <= OpJRGtF ? OpBGt : OpBGe;
                const bool when = k == OpJRStrictEqT || k == OpJRLtT || k == OpJRLeT || k == OpJRGtT || k == OpJRGeT;
                jumpOn(as, when, o[3]);
                return true;
            }
            case OpJILtT: case OpJILtF: case OpJILeT: case OpJILeF: case OpJIGtT: case OpJIGtF: case OpJIGeT: case OpJIGeF: {
                keeps_ = true;
                const Opc k = static_cast<Opc>(o[0]);
                if (exact(o[1])) {
                    a_.cmp64Imm(known(o[1])->g, static_cast<int32_t>(o[2]));
                    static constexpr int kSigned[] = {L, GE, LE, G, G, LE, GE, L};   // (<, <=, >, >=: when true, when false)
                    jumpTo(kSigned[k - OpJILtT], o[3]);
                    return true;
                }
                a_.movapd(XMM0, numberIn(o[1]));
                immediate(XMM1, static_cast<int32_t>(o[2]));
                const Opc as = k <= OpJILtF ? OpBLt : k <= OpJILeF ? OpBLe : k <= OpJIGtF ? OpBGt : OpBGe;
                const bool when = k == OpJILtT || k == OpJILeT || k == OpJIGtT || k == OpJIGeT;
                jumpOn(as, when, o[3]);
                return true;
            }
            case OpJIStrictEqT: case OpJIStrictEqF: {
                const bool when = o[0] == OpJIStrictEqT;
                a_.load(RAX, RBX, reg(o[1]));
                a_.cmp(RAX, R13);
                // Not a number: never equal.
                if (when) {
                    jumpTo(AE, pc + 4);
                } else {
                    jumpTo(AE, o[3]);
                }
                a_.movqToX(XMM0, RAX);
                immediate(XMM1, static_cast<int32_t>(o[2]));
                jumpOn(OpBStrictEq, when, o[3]);
                return true;
            }
            default: return false;
        }
    }
};

}  // namespace

std::unique_ptr<Code> compile(const std::vector<uint32_t>& ops, const std::vector<uint32_t>& starts, const std::vector<uint64_t>& consts,
                              const Helpers& helpers, const Layout& layout, const Place* places, const std::vector<uint32_t>& avoid,
                              const std::vector<Inline>& inlines, const Caches& caches) {
    if (!enabled() || starts.empty()) return nullptr;
    std::vector<uint8_t> bytes;
    std::unique_ptr<Code> code(new Code);
    Compiler c(ops, starts, consts, helpers, layout, places, avoid, inlines, caches);
    if (!c.run(bytes, code->entry_, code->fast_, code->whole_)) return nullptr;
    code->pure_ = !c.callsOut();
    const size_t page = 4096;
    const size_t size = (bytes.size() + page - 1) / page * page;
    void* m = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (m == MAP_FAILED) return nullptr;
    std::memcpy(m, bytes.data(), bytes.size());
    if (mprotect(m, size, PROT_READ | PROT_EXEC) != 0) {
        munmap(m, size);
        return nullptr;
    }
    code->mem_ = m;
    code->size_ = size;
    return code;
}

#else

std::unique_ptr<Code> compile(const std::vector<uint32_t>&, const std::vector<uint32_t>&, const std::vector<uint64_t>&, const Helpers&,
                              const Layout&, const Place*, const std::vector<uint32_t>&, const std::vector<Inline>&, const Caches&) {
    return nullptr;
}

#endif

}  // namespace fbx::xweb::js::jit
