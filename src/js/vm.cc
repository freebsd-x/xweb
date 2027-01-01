// The bytecode VM: a function's tree compiled once to a flat list of register
// instructions, then run in a loop instead of walked node by node.
//
// Where it pays: a function's own variables are registers (slots on the C++ stack, found
// by number), not names in a scope looked up by hash; a call makes no scope at all; and
// each step is one switch, not a recursive walk with a frame per node.
//
// What it runs, so far: functions with plain parameters, no super, no new.target, no
// direct eval, not generators or async. Anything else is the tree-walker's, decided once
// per function when it's first called. The two meet at calls (each side calls the other
// through Runtime::call) and at scopes: a variable a nested function or class may see
// lives in a real scope (an Env, as the tree-walker's), at a place known when compiled;
// the rest are registers. Names from outside are read and written by name, as the
// tree-walker does.
//
// XWEB_NO_VM=1: everything by the tree-walker. XWEB_VM_STATS=1: which functions weren't
// compiled, and why, as they're met.

#include <stdlib.h>   // alloca

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "bigint.h"
#include "coroutine.h"
#include "interpreter.h"
#include "jit.h"
#include "vm_ops.h"

#if __has_feature(address_sanitizer)
// Machine code takes a vector's next place by itself (directLayout), and AddressSanitizer
// doesn't hear of it: what's there isn't past the end. (All its other checks stay on.)
extern "C" const char* __asan_default_options() { return "detect_container_overflow=0"; }
#endif

namespace fbx::xweb::js {

namespace {

// (The instructions: vm_ops.h.)

constexpr uint32_t kNone = 0xFFFFFFFFu;
// A function's registers: on the machine stack up to so many (8 bytes each), on the heap
// past that (a bundle's one module function, its every top-level name a register); and no
// more than so many at all.
constexpr uint32_t kStackRegs = 2000, kMaxRegs = 1u << 20;
// A finally's kinds of leaving: normally, by return, by a throw; then each jump out.
constexpr int kFinNormal = 0, kFinReturn = 1, kFinThrow = 2, kFinJumps = 3;

}  // namespace

struct VmCode {
    std::vector<uint32_t> ops;
    std::vector<uint32_t> starts;   // where each instruction begins (the JIT's walk)
    // Machine code (jit.h), once it's been run enough: calls and loop turns counted.
    std::unique_ptr<jit::Code> jit;
    uint32_t heat = 0;
    bool jit_tried = false;
    bool strict = false;   // the function's
    bool mapped = false;   // arguments[i] and parameter i are one, and one of them is written (Compiler::mapped)
    bool light = false;   // machine code from end to end: called without runVm (runLight)
    bool pure = false;        // light, and works on nothing but its registers
    // Where a direct call goes in (jit::Direct), while it's light; and the program it's of,
    // once its calls have been noted.
    const void* direct_fn = nullptr;
    const void* direct_at = nullptr;
    const Program* prog = nullptr;
    // Where its fast paths said no, how often; those that keep saying it are left to the
    // interpreter next time it's compiled (a few times at most). Earlier code is kept:
    // calls further up may still be in it.
    std::unordered_map<uint32_t, uint32_t> jit_misses;
    std::vector<uint32_t> jit_avoid;
    // The loop whose values weren't as the machine code guessed, just now (its place, and
    // 1), or the element that was no number; how often one wasn't; and those compiled again for it (jit::Caches).
    uint32_t jit_wrong = 0, jit_wrongs = 0;
    std::vector<uint32_t> jit_guessed_wrong;
    std::vector<std::unique_ptr<jit::Code>> jit_retired;
    std::vector<jit::Place> places;   // per node: a name's variable, for machine code (made once)
    // Per OpCall, until it's compiled: the function it's called (of the same script), or
    // null once it's called another (jit::Inline).
    std::unordered_map<uint32_t, FunctionInfo*> calls_seen;
    // Compiled, its calls are noted by the machine code's (JitHelpers::call) this many
    // times more, and compiled again for one to be done in place; each once (inline_tried).
    uint32_t inline_notes = 0;
    uint32_t inline_recompiles = 0;
    std::vector<uint32_t> inline_tried;
    std::vector<uint32_t> calls_changed;   // those that called another since (noteCall)
    // As a constructor: where its function's shape has "prototype" (JitHelpers::made).
    const Shape* ctor_shape = nullptr;
    uint32_t ctor_slot = 0;
    std::vector<Value> consts;
    // What its instructions name by number. Those of the function's body are in `names`,
    // or in `kept` when more is asked of them (KeepWhatRuns; see fullNode).
    std::vector<Name*> nodes;
    std::vector<Name> names;
    std::unique_ptr<NodeArena> kept;
    struct Handler {
        uint32_t start, end, target, reg;
        uint32_t env_depth = 0;   // how many block scopes deep its target is
        // A finally's: where it starts and its kind register, for a generator's return()
        // at a yield inside (it runs the finally, then returns).
        bool is_finally = false;
        uint32_t kind_reg = 0, fin_start = 0;
    };
    std::vector<Handler> handlers;   // innermost first
    // A member access's last find, by its node: the shape of the object it was read from
    // and where in it, or how far up the chain and those objects' shapes. Checked against
    // the live objects each time (never read through a pointer kept here).
    struct PropCache {
        const Shape* shape = nullptr;      // the receiver's
        const Shape* up1 = nullptr;        // its prototype's (when found there or further)
        const Shape* up2 = nullptr;        // that one's prototype's
        uint32_t depth = 0;                // 0: own, 1, 2
        uint32_t slot = 0;
        // The key is one a script function makes its own of later (length, name...): an
        // object on the way that hasn't yet can't be answered for by its shape. (For any
        // other key one that hasn't is as its shape says: it has nothing else.)
        bool lazy = false;
        // A set that added the key: the receiver's shape after (shape before), its chain's.
        const Shape* added = nullptr;
        const Shape* chain[3] = {};
    };
    // The last sets o[k] = v by a string k, by the string itself and o's shape before.
    struct KeyedSets {
        static constexpr size_t kWays = 16;
        struct Way {
            JSString key;   // (held, so that it's that string while it's here)
            PropCache c;
        };
        Way ways[kWays];
        Way& of(const std::u16string* key, const Shape* shape) noexcept {
            return ways[((reinterpret_cast<uintptr_t>(key) >> 5) ^ (reinterpret_cast<uintptr_t>(shape) >> 6)) % kWays];
        }
    };
    std::unique_ptr<KeyedSets> keyed_sets;
    // A table with room for those nodes only that one kind of instruction names: they're
    // numbered in a row (Compiler::numberNodes), from `first`. Most nodes are none of
    // these kinds, and with a slot for each the tables were 37 MB on naver.com.
    struct Range {
        uint32_t first = 0, count = 0;
        // Its place in the table, or past any table's end when it's not one of them.
        [[nodiscard]] uint32_t of(uint32_t node) const noexcept { return node - first; }
    };
    Range set_nodes, free_nodes;   // OpSetNamed's and OpDefineNamed's; names' from outside
    uint32_t gets = 0;             // OpGetNamed's: the first so many, as the machine code has them
    std::vector<PropCache> get_cache, set_cache;   // of gets; of set_nodes
    // A get's other finds, past the one in get_cache (which the machine code checks
    // itself), for a place that meets objects of several shapes: each the shapes from the
    // receiver up to where the key was, or to the chain's end when it's nowhere (then
    // it's undefined). Made at a place's first other shape; never moved.
    struct MoreGets {
        static constexpr uint32_t kWays = 4, kDepth = 16;
        struct Way {
            const Shape* chain[kDepth] = {};
            uint8_t n = 0;          // shapes in chain (0: none kept)
            bool absent = false;    // found nowhere
            bool lazy = false;      // as PropCache's
            uint32_t slot = 0;      // where, in chain[n - 1]'s object
        };
        Way ways[kWays];
        uint32_t next = 0;          // the next to fill, round and round
        // How often a find was tried here, and failed (no shape on the way: a proxy's, a
        // window's): where most do, finding is mostly given up (one in 256 still tried).
        uint32_t tries = 0, fails = 0;
        [[nodiscard]] bool givenUp() const noexcept { return fails >= 32 && fails * 4 > tries * 3; }
    };
    std::vector<std::unique_ptr<MoreGets>> more_gets;
    // A set's other finds, past the one in set_cache, for a place that meets objects of
    // several shapes (youtube.com's signals' producersTail, consumersTail, recomputing):
    // each as set_cache's, a writable own property's shape and slot or the shape a key
    // added made. Made at a place's first other shape; never moved.
    struct MoreSets {
        static constexpr uint32_t kWays = 4;
        PropCache ways[kWays];
        uint32_t next = 0;   // the next to fill, round and round
    };
    std::vector<std::unique_ptr<MoreSets>> more_sets;
    // As a constructor: how many properties its objects had by its end (room made for them).
    uint32_t ctor_props = 0;
    std::vector<uint32_t> stubs;     // where a finally's jumps out go on
    uint32_t nregs = 0;
    uint32_t nparams = 0;
    // The function's own scope, for what nested functions may see: made at each call
    // when there's anything to keep there, its names in this order.
    bool needs_env = false;
    struct EnvName {
        std::u16string name;
        bool lexical;
        bool is_const;
    };
    std::vector<EnvName> env_names;
    std::vector<std::vector<EnvName>> block_envs;
    // Of free_nodes: where a name found on the global object was (its place there, and the
    // scope generation it was found in).
    struct GlobalCache {
        uint64_t gen = 0;
        uint32_t pos = 0;
    };
    std::vector<GlobalCache> globals;
};
// One of a compiled function's nodes that's kept in full: a function, a class, a template,
// a regular expression.
inline Node* fullNode(Name* n) noexcept { return static_cast<Node*>(n); }

namespace {

struct Unsupported {
    const char* why;
};

// The numbers of a function's nodes while it's compiled, in one flat table, its room kept for
// the next function. (A page's start compiles thousands, each once: a block of memory for each
// of their nodes, made and let go, was a good part of compiling them.)
class NodeNumbers {
public:
    NodeNumbers() {
        slots_.swap(spare());
        if (slots_.size() < kLeast) slots_.resize(kLeast);
        std::fill_n(slots_.begin(), kLeast, Slot{});
    }
    ~NodeNumbers() {
        if (slots_.size() <= kKept) slots_.swap(spare());
    }
    NodeNumbers(const NodeNumbers&) = delete;
    NodeNumbers& operator=(const NodeNumbers&) = delete;
    // n's number: the one it has, or `number` from now on.
    uint32_t of(const Node* n, uint32_t number) {
        if (count_ * 2 >= room_) grow();
        Slot& s = slots_[at(n)];
        if (!s.node) {
            s = {n, number};
            ++count_;
        }
        return s.number;
    }

private:
    struct Slot {
        const Node* node = nullptr;
        uint32_t number = 0;
    };
    static constexpr size_t kLeast = 64, kKept = 16384;   // (powers of two)
    static std::vector<Slot>& spare() {
        static thread_local std::vector<Slot> room;
        return room;
    }
    // Where it is, or is to go.
    size_t at(const Node* n) const {
        const uint64_t h = (reinterpret_cast<uintptr_t>(n) >> 3) * 0x9E3779B97F4A7C15ull;
        size_t i = static_cast<size_t>(h >> 32) & (room_ - 1);
        while (slots_[i].node && slots_[i].node != n) i = (i + 1) & (room_ - 1);
        return i;
    }
    void grow() {
        std::vector<Slot> had;
        had.reserve(count_);
        for (size_t i = 0; i < room_; ++i)
            if (slots_[i].node) had.push_back(slots_[i]);
        const size_t room = room_ * 2;
        if (slots_.size() < room) slots_.resize(room);
        room_ = room;
        std::fill_n(slots_.begin(), room_, Slot{});
        for (const Slot& s : had) slots_[at(s.node)] = s;
    }
    std::vector<Slot> slots_;
    size_t room_ = kLeast, count_ = 0;   // (only the first room_ are in use)
};

class Compiler {
public:
    explicit Compiler(FunctionInfo* info) : info_(info), code_(std::make_shared<VmCode>()) {}
    void surveyOne(FunctionInfo* fn) { (void)namesIn(fn); }
    void surveyAll(Node* root) { survey(root, false); }

    std::shared_ptr<VmCode> run() {
        FunctionInfo& f = *info_;
        if (f.is_generator && !f.simple_params) fail("generator with parameter patterns");   // (they're bound at the call)
        if (f.own_arguments) fail("f.arguments");
        if (f.params.size() > 255) fail("too many parameters");
        // What nested functions and classes may see of this one's variables: every name
        // used anywhere inside them (more than they need, never less).
        for (Node* p : f.params) survey(p, false);
        if (f.expression_body) survey(f.body, false);
        else
            for (Node* k : f.body->kids) survey(k, false);
        if (direct_eval_) fail("direct eval");
        code_->needs_env = makes_functions_;
        code_->strict = f.strict;
        // In sloppy code, a parameter and its place in `arguments` are one variable: a plugin of
        // old changes its first parameter, and passes `arguments` on. (Where neither's written
        // there's nothing to it. Not known of: writes by functions inside, or by what `arguments`
        // is passed to.) Such a function isn't made machine code of.
        code_->mapped = code_->jit_tried = (writes_param_ || writes_arguments_) && !f.strict && f.simple_params && f.uses_arguments && !f.arrow && !f.is_generator && !f.is_async;
        scopes_.emplace_back();
        scope_env_.push_back(-1);
        if (!f.simple_params) {
            params();
        } else {
        // Parameters first: argument i is register i. (A repeated name: the last one.)
        for (Node* p : f.params) {
            if (p->kind != N::Identifier) fail("parameter pattern");
            scopes_.back()[p->str] = Local{next_++, false, false};
        }
        code_->nparams = next_;
        floor_ = next_;
        // A parameter nested functions see: into the scope at the start.
        for (size_t i = 0; i < f.params.size(); ++i) {
            Local& l = scopes_.back()[f.params[i]->str];
            if (l.reg != i || !captured(f.params[i]->str)) continue;   // (a repeated name's earlier one)
            l.slot = envSlot(f.params[i]->str, false, false);
            emit(OpInitCap, {capArg(l), static_cast<uint32_t>(i)});
        }
        }
        // arguments (not an arrow's: that's its enclosing function's, found by name).
        if (f.uses_arguments && !f.arrow && !scopes_.back().count(u"arguments")) {
            Local& l = declareVar(u"arguments");
            if (l.slot >= 0) {
                const uint32_t t = temp();
                emit(OpArguments, {t});
                emit(OpInitCap, {capArg(l), t});
                next_ = floor_;
            } else if (!f.is_generator && !f.is_async) {
                // Made when something but `arguments.length` and `arguments[i]` is asked of
                // them: mostly a loop copies them (what compilers make of `...args`).
                emit(OpEmpty, {l.reg});
                later_arguments_ = &l;
                // (Made from the parameters' registers: not where they're in a scope.)
                if (code_->mapped)
                    for (const Node* p : f.params)
                        if (const auto it = scopes_.back().find(p->str); it != scopes_.back().end() && it->second.slot >= 0) {
                            emit(OpNeedArguments, {l.reg});
                            break;
                        }
            } else {
                emit(OpArguments, {l.reg});
            }
        }
        for (const auto& name : f.var_names)
            if (!scopes_.back().count(name)) (void)declareVar(name);
        // Function declarations, made now (over a var of the same name).
        for (Node* d : f.function_decls) {
            Local& l = scopes_.back().count(d->str) ? scopes_.back()[d->str] : declareVar(d->str);
            const uint32_t t = temp();
            emit(OpClosure, {t, node(d)});
            if (l.slot >= 0) emit(OpInitCap, {capArg(l), t});
            else emit(OpMov, {l.reg, t});
            next_ = floor_;
        }
        floor_ = next_;
        max_ = std::max(max_, next_);
        if (f.expression_body) {
            site(f.body);   // (an arrow's errors are its own, not its caller's line)
            const uint32_t r = value(f.body);
            emit(OpReturn, {r});
        } else {
            enterLexical(f.body->lexical, f.body->kids, true);
            for (Node* s : f.body->kids) {
                if (s->kind == N::FunctionDecl) continue;   // made at the start
                stmt(s);
            }
            if (code_->nparams == 0 && next_ == 0) next_ = 1;
            emit(OpReturnUndef, {});
        }
        // A finally's jumps out, each on to the next finally or to where it was going.
        for (const Stub& s : stubs_) {
            code_->stubs.push_back(here());
            for (uint32_t i = 0; i < s.pops; ++i) emit(OpPopEnv, {});
            if (s.next_finally) {
                emit(OpInt, {s.next_kind_reg, static_cast<uint32_t>(s.next_kind)});
                if (s.next_finally->start == kNone) fail("finally not placed");
                jumpTo(OpJump, {}, s.next_finally->start);
            } else {
                patchTo(jumpFwd(OpJump), s.target_label);
            }
        }
        for (Label* l : labels_owned_) resolve(*l);
        if (max_ > kMaxRegs) fail("too many registers");
        numberNodes();
        code_->globals.resize(code_->free_nodes.count);
        code_->nregs = std::max(max_, next_);
        if (code_->nregs == 0) code_->nregs = 1;
        return code_;
    }

private:
    struct Local {
        uint32_t reg;
        bool lexical;   // let, const: has a dead zone
        bool is_const;
        int slot = -1;  // kept in a scope (a nested function may see it): its place there
        uint32_t env_depth = 0;   // which scope: the function's (0), or a block's that deep
    };
    // A scope variable's operand: how many scopes out from where it's used, and its place.
    uint32_t capArg(const Local& l) const {
        const uint32_t hops = env_depth_ - l.env_depth;
        if (hops > 255 || l.slot > 0xFFFFFF) throw Unsupported{"scopes too deep"};
        return (hops << 24) | static_cast<uint32_t>(l.slot);
    }
    // Leaving block scopes down to depth `to`, on a jump away (the code after it is still
    // at this depth).
    void popEnvsKeep(uint32_t to) {
        for (uint32_t d = env_depth_; d > to; --d) emit(OpPopEnv, {});
    }

    // Parameters with patterns, defaults or a rest: argument i in register i, then each
    // bound in turn to its names, which are in their dead zone until then (`(a = b, b)`
    // throws).
    void params() {
        FunctionInfo& f = *info_;
        size_t positional = f.params.size();
        if (!f.params.empty() && f.params.back()->kind == N::Rest) --positional;
        next_ = static_cast<uint32_t>(positional);
        code_->nparams = next_;
        max_ = std::max(max_, next_);
        floor_ = next_;
        std::vector<std::u16string> names;
        for (Node* p : f.params) patternNames(p, names);
        Scope& sc = scopes_.back();
        for (const auto& name : names) {
            if (sc.count(name)) continue;
            Local l{next_++, true, false};
            if (captured(name)) {
                l.slot = envSlot(name, true, false);
            } else {
                emit(OpEmpty, {l.reg});
            }
            sc[name] = l;
        }
        floor_ = next_;
        max_ = std::max(max_, next_);
        for (size_t i = 0; i < f.params.size(); ++i) {
            Node* p = f.params[i];
            TempMark m(*this);
            if (p->kind == N::Rest) {
                const uint32_t x = temp();
                emit(OpRestArgs, {x, static_cast<uint32_t>(i)});
                bindPattern(p->a, x, Bind::Let);
                break;
            }
            bindPattern(p, static_cast<uint32_t>(i), Bind::Let);
        }
        // Bound: no dead zone from here on (a var of the same name shares it).
        for (auto& [name, l] : sc) l.lexical = false;
    }

    // ── What nested functions see ──

    bool captured(const std::u16string& name) const { return seen_inside_.count(name) != 0; }
    int envSlot(const std::u16string& name, bool lexical, bool is_const) {
        code_->needs_env = true;
        code_->env_names.push_back({name, lexical, is_const});
        return static_cast<int>(code_->env_names.size() - 1);
    }
    // A var-scoped name (a var, arguments, a function declaration): a register, or a place
    // in the scope.
    Local& declareVar(const std::u16string& name) {
        Local& l = scopes_.back()[name];
        l = Local{next_++, false, false};
        if (captured(name)) l.slot = envSlot(name, false, false);
        floor_ = std::max(floor_, next_);
        max_ = std::max(max_, next_);
        return l;
    }
    // Every name used inside nested functions and classes; and whether there's a direct
    // eval anywhere (then any name may be read, by text: not compiled).
    void survey(Node* n, bool inside) {
        if (!n) return;
        if (++survey_depth_ > 2000) fail("nested too deeply");
        struct Out {
            int& d;
            ~Out() { --d; }
        } out{survey_depth_};
        const bool fn_like = n->fn || n->kind == N::ClassExpr || n->kind == N::ClassDecl;
        if (fn_like) makes_functions_ = true;
        const bool in = inside || fn_like;
        if (!in) noteWrites(n);
        if (in && (n->kind == N::Identifier)) sees(n);
        if (n->kind == N::Call && n->a && n->a->kind == N::Identifier && n->a->str == u"eval") direct_eval_ = true;
        // (A shorthand property's value is its name.)
        if (in && n->kind == N::Property && (n->flags & kShorthand)) sees(n);
        // Inside a nested function, a block's own names (a loop's, a switch's) are its own.
        // (What a for-of goes over and a switch is on are read outside them. Many names:
        // left as if they were from outside, which is only slower.)
        const size_t bound_before = bound_.size();
        const bool binds = in && n->lexical && n != function_body_ && bound_.size() + n->lexical->size() <= 48;
        const bool b_outside = n->kind == N::ForOf || n->kind == N::ForIn, a_outside = n->kind == N::Switch;
        if (binds && b_outside) survey(n->b, in);
        if (binds && a_outside) survey(n->a, in);
        if (binds) bound_.insert(bound_.end(), n->lexical->begin(), n->lexical->end());
        if (!(binds && a_outside)) survey(n->a, in);
        if (!(binds && b_outside)) survey(n->b, in);
        survey(n->c, in);
        survey(n->d, in);
        for (Node* k : n->kids) survey(k, in);
        if (n->fn) {
            const FunctionNames& inner = namesIn(n->fn);
            if (inner.eval) direct_eval_ = true;
            for (const std::u16string_view name : inner.names)
                if (!bound(name)) seen_inside_.insert(name);
        }
        bound_.resize(bound_before);
    }
    bool bound(std::u16string_view name) const { return std::find(bound_.begin(), bound_.end(), name) != bound_.end(); }
    // A name used inside: as the script's text has it, or kept by its Program (the nodes go).
    void sees(const Node* n) {
        const std::u16string_view name = n->str;
        if (seen_inside_.count(name) || bound(name)) return;
        Program& prog = *info_->program;
        const std::u16string_view text = prog.text;
        if (n->offset <= text.size() && text.substr(n->offset, name.size()) == name) seen_inside_.insert(text.substr(n->offset, name.size()));
        else seen_inside_.insert(*prog.kept_names.emplace(name).first);
    }
    // The names a function takes from outside it (used in it or in one inside it, and not its
    // own): worked out once, for the functions it's in to have when each is compiled. (Read
    // again for each, one in a module in a bundle was read as deep as it was in: daum.net's
    // took a fifth of its scripts' time. With its own among them, a loop anywhere around made
    // a scope each turn for a variable of the same name, i in minified code: 350 ns, not 13.)
    const FunctionNames& namesIn(FunctionInfo* fn) {
        if (fn->names) return *fn->names;
        std::unordered_set<std::u16string_view> outer, elsewhere;
        outer.swap(seen_inside_);
        std::vector<std::u16string_view> outer_bound;
        outer_bound.swap(bound_);
        const Node* const outer_body = std::exchange(function_body_, fn->body);
        const bool eval = std::exchange(direct_eval_, false);
        std::vector<std::u16string> params;
        for (Node* p : fn->params) patternNames(p, params);
        const auto notParams = [&] {
            for (const std::u16string& name : params) seen_inside_.erase(name);
        };
        // A default's names may be the parameters, not the body's variables; a class's
        // fields' (kept with its constructor) are neither.
        for (Node* fld : fn->fields) survey(fld, true);
        elsewhere.swap(seen_inside_);
        for (Node* p : fn->params)
            if (p && p->kind != N::Identifier) survey(p, true);
        notParams();
        elsewhere.insert(seen_inside_.begin(), seen_inside_.end());
        seen_inside_.clear();
        if (fn->body) survey(fn->body, true);
        notParams();
        for (const std::u16string& name : fn->var_names) seen_inside_.erase(name);
        for (const Node* f : fn->function_decls) seen_inside_.erase(f->str);
        if (fn->body && fn->body->lexical)
            for (const std::u16string& name : *fn->body->lexical) seen_inside_.erase(name);
        seen_inside_.insert(elsewhere.begin(), elsewhere.end());
        // A nested function that uses `arguments` or `this`: they're found in this
        // function's scope by name (arguments) or as its function scope (this).
        if (fn->uses_arguments) seen_inside_.insert(u"arguments");
        auto made = std::make_shared<FunctionNames>();
        made->names.assign(seen_inside_.begin(), seen_inside_.end());
        made->eval = direct_eval_;
        fn->names = std::move(made);
        seen_inside_.swap(outer);
        bound_.swap(outer_bound);
        function_body_ = outer_body;
        direct_eval_ = eval;
        return *fn->names;
    }
    using Scope = std::unordered_map<std::u16string, Local>;

    // A place in the code jumps go to, known later: the operands to fill in when it is.
    struct Label {
        uint32_t at = kNone;
        std::vector<uint32_t> uses;
    };
    struct Finally;
    // A jump out through finally blocks: from a finally to the next, or to its target.
    struct Stub {
        uint32_t pops = 0;   // block scopes to leave on the way
        Finally* next_finally = nullptr;
        uint32_t next_kind_reg = 0;
        int next_kind = 0;
        Label* target_label = nullptr;
    };
    struct Finally {
        uint32_t kind_reg, val_reg;
        uint32_t env_depth = 0;
        std::vector<uint32_t> starts;   // jumps to its start, filled in when it's placed
        uint32_t start = kNone;
    };
    // A statement break and continue can leave: a loop, a switch, a labeled block.
    struct Target {
        std::vector<std::u16string> labels;
        bool loop = false;
        bool breakable = true;   // (a labeled block: only by its label)
        Label* brk = nullptr;
        Label* cont = nullptr;
        size_t finally_depth = 0;
        size_t cont_depth = SIZE_MAX;   // a continue's, when it's inside a finally of the loop's own (for-of)
        uint32_t env_depth = 0;          // block scopes at its break target
        uint32_t cont_env_depth = 0;     // and at its continue target
    };

    [[noreturn]] void fail(const char* why) { throw Unsupported{why}; }

    // ── Code ──

    // A node's number, as an operand: a type of its own, so that where each is written is
    // known (numberNodes changes them).
    struct NodeRef {
        uint32_t at;
    };
    struct Arg {
        Arg(uint32_t v) : value(v) {}
        Arg(NodeRef n) : value(n.at), node(true) {}
        uint32_t value;
        bool node = false;
    };
    void emit(Opc op, std::initializer_list<Arg> args) {
        code_->starts.push_back(static_cast<uint32_t>(code_->ops.size()));
        code_->ops.push_back(op);
        for (const Arg& a : args) {
            if (a.node) {
                node_args_.push_back(here());
                node_uses_[a.value] |= useOf(op);
            }
            code_->ops.push_back(a.value);
        }
    }
    // Which of the tables an instruction has for its node.
    enum Use : uint8_t { kGets = 1, kSets = 2, kFree = 4 };
    static uint8_t useOf(Opc op) {
        switch (op) {
            case OpGetNamed: return kGets;
            case OpSetNamed: case OpDefineNamed: return kSets;
            case OpLoadFree: case OpLoadCallee: case OpTypeofFree: case OpStoreFree: case OpAppendFree: case OpDeleteFree: return kFree;
            default: return 0;
        }
    }
    // The nodes in their last order: gets' first, then sets', names' from outside, and the
    // rest, so that each table is only as long as its own (one that's two kinds is in both
    // ranges, which may take in a few others).
    void numberNodes() {
        static constexpr uint8_t kPlace[8] = {7, 1, 3, 2, 5, 0, 4, 0};   // by its uses
        const size_t many = code_->nodes.size();
        std::vector<uint32_t> order(many), number(many);
        // (By counting: there are only so many places.)
        uint32_t next[9] = {};
        for (uint32_t i = 0; i < many; ++i) ++next[kPlace[node_uses_[i]] + 1];
        for (int k = 1; k < 9; ++k) next[k] += next[k - 1];
        for (uint32_t i = 0; i < many; ++i) order[next[kPlace[node_uses_[i]]]++] = i;
        std::vector<Name*> nodes(many);
        const auto take = [](VmCode::Range& range, uint32_t i) {
            if (range.count == 0) range.first = i;
            range.count = i - range.first + 1;
        };
        for (uint32_t i = 0; i < many; ++i) {
            nodes[i] = code_->nodes[order[i]];
            number[order[i]] = i;
            const uint8_t uses = node_uses_[order[i]];
            if (uses & kGets) code_->gets = i + 1;
            if (uses & kSets) take(code_->set_nodes, i);
            if (uses & kFree) take(code_->free_nodes, i);
        }
        code_->nodes = std::move(nodes);
        for (uint32_t at : node_args_) code_->ops[at] = number[code_->ops[at]];
        code_->ops.shrink_to_fit();
        code_->starts.shrink_to_fit();
        code_->consts.shrink_to_fit();
    }
    std::vector<uint32_t> node_args_;   // where in ops there's a node's number
    std::vector<uint8_t> node_uses_;    // per node
    uint32_t here() const { return static_cast<uint32_t>(code_->ops.size()); }
    NodeRef node(Node* n) {
        const auto i = static_cast<uint32_t>(code_->nodes.size());
        if (const uint32_t has = node_index_.of(n, i); has != i) return {has};
        code_->nodes.push_back(n);
        node_uses_.push_back(0);
        return {i};
    }
    // A call or new, with what it calls as an error has it (runVm's calleeName).
    NodeRef callSite(Node* n) {
        const Node* c = n->a;
        if (c->kind == N::OptionalChain) c = c->a;
        if (n->str.empty() && (c->kind == N::Identifier || (c->kind == N::Member && !(c->flags & kComputed)))) n->str = c->str;
        return node(n);
    }
    uint32_t constant(Value v) {
        // A string once per function, however often written: then `x = 'a'; ... x === 'a'`
        // compare the same string, which the JIT sees by its bits without a call.
        if (v.isString()) {
            auto [it, fresh] = string_consts_.try_emplace(std::u16string(v.stringView()), static_cast<uint32_t>(code_->consts.size()));
            if (!fresh) return it->second;
        }
        code_->consts.push_back(std::move(v));
        return static_cast<uint32_t>(code_->consts.size() - 1);
    }
    std::unordered_map<std::u16string, uint32_t> string_consts_;
    // A jump whose target comes later: where its target operand is.
    uint32_t jumpFwd(Opc op, std::initializer_list<Arg> args = {}) {
        emit(op, args);
        code_->ops.push_back(kNone);
        return here() - 1;
    }
    void jumpTo(Opc op, std::initializer_list<Arg> args, uint32_t target) {
        emit(op, args);
        code_->ops.push_back(target);
    }
    void patchHere(uint32_t at) { code_->ops[at] = here(); }
    Label* newLabel() {
        labels_owned_.push_back(new Label);
        owned_.emplace_back(labels_owned_.back());
        return labels_owned_.back();
    }
    void place(Label* l) { l->at = here(); }
    void patchTo(uint32_t at, Label* l) { l->uses.push_back(at); }
    void resolve(Label& l) {
        if (l.uses.empty()) return;
        if (l.at == kNone) fail("unplaced label");
        for (uint32_t u : l.uses) code_->ops[u] = l.at;
    }

    // ── Registers ──

    uint32_t temp() {
        const uint32_t r = next_++;
        max_ = std::max(max_, next_);
        return r;
    }
    struct TempMark {
        Compiler& c;
        uint32_t saved;
        explicit TempMark(Compiler& comp) : c(comp), saved(comp.next_) {}
        ~TempMark() { c.next_ = std::max(saved, c.floor_); }
    };

    const Local* findLocalAsIs(const std::u16string& name) const {
        for (size_t i = scopes_.size(); i-- > 0;)
            if (auto it = scopes_[i].find(name); it != scopes_[i].end()) return &it->second;
        return nullptr;
    }
    const Local* findLocal(const std::u16string& name) {
        const Local* l = findLocalAsIs(name);
        if (l && l == later_arguments_) emit(OpNeedArguments, {l->reg});
        return l;
    }
    // Whether an expression is `arguments`, put off.
    const Local* laterArguments(const Node* e) const {
        if (!later_arguments_ || e->kind != N::Identifier || e->str != u"arguments") return nullptr;
        const Local* l = findLocalAsIs(e->str);
        return l == later_arguments_ ? l : nullptr;
    }
    const Local* later_arguments_ = nullptr;
    bool writes_param_ = false, writes_arguments_ = false;   // in its own code (see VmCode::mapped)
    // Of a survey of its own code: whether this writes one of either.
    void noteWrites(const Node* n) {
        if (info_->strict || !info_->uses_arguments || info_->arrow) return;
        const auto to = [&](Node* t) {
            if (!t) return;
            if (t->kind == N::Member) {
                if (t->a->kind == N::Identifier && t->a->str == u"arguments") writes_arguments_ = true;
                return;
            }
            std::vector<std::u16string> names;
            patternNames(t, names);
            for (const Node* p : info_->params)
                if (p->kind == N::Identifier && std::ranges::find(names, std::u16string(p->str)) != names.end()) writes_param_ = true;
        };
        switch (n->kind) {
            case N::Assign: case N::Update: case N::ForIn: case N::ForOf: to(n->a); break;
            case N::VarDecl:
                for (const Node* d : n->kids)
                    if (d->b) to(d->a);
                break;
            default: break;
        }
    }
    // The parameter this is, when what's written to it shows in `arguments` (-1: isn't, or doesn't).
    int mappedParam(const Local* l) const {
        if (!code_->mapped || !l || !later_arguments_) return -1;
        for (size_t i = 0; i < info_->params.size(); ++i) {
            const auto it = scopes_[0].find(info_->params[i]->str);
            if (it != scopes_[0].end() && &it->second == l && l->reg == i) return static_cast<int>(i);
        }
        return -1;
    }
    void paramWritten(const Local* l, uint32_t v) {
        if (const int i = mappedParam(l); i >= 0) emit(OpArgSync, {later_arguments_->reg, static_cast<uint32_t>(i), v});
    }
    // After a write to arguments[…].
    void argumentsWritten(const Node* t) {
        if (!code_->mapped || !later_arguments_ || t->kind != N::Member || t->a->kind != N::Identifier || t->a->str != u"arguments" ||
            findLocalAsIs(u"arguments") != later_arguments_) return;
        for (size_t i = 0; i < info_->params.size(); ++i) {
            const Local& l = scopes_[0].find(info_->params[i]->str)->second;
            if (mappedParam(&l) != static_cast<int>(i)) continue;
            if (l.slot < 0) {
                emit(OpParamSync, {later_arguments_->reg, static_cast<uint32_t>(i), l.reg});
                continue;
            }
            TempMark m(*this);
            const uint32_t v = temp();
            emit(OpLoadCap, {v, capArg(l), node(info_->params[i])});
            emit(OpParamSync, {later_arguments_->reg, static_cast<uint32_t>(i), v});
            emit(OpStoreCap, {capArg(l), v, node(info_->params[i])});
        }
    }

    // A block's let, const (and their dead zones): registers of their own, below any temp.
    // Returns the block scope it made (an index in block_envs; it's entered now), or -1.
    int enterLexical(const std::vector<std::u16string>* names, const std::vector<Node*>& stmts, bool top = false) {
        scopes_.emplace_back();
        scope_env_.push_back(-1);
        // Its functions, made as it's entered. (In strict code; in sloppy code each is also
        // the function's var once it's reached, which isn't compiled.)
        std::vector<Node*> functions;
        if (!top && info_->strict)
            for (Node* s : stmts)
                if (s && s->kind == N::FunctionDecl) functions.push_back(s);
        if (!names && functions.empty()) return -1;
        std::unordered_set<std::u16string> consts;
        for (Node* s : stmts)
            if (s && s->kind == N::VarDecl && (s->flags & kConst))
                for (Node* d : s->kids) {
                    std::vector<std::u16string> names;
                    patternNames(d->a, names);
                    consts.insert(names.begin(), names.end());
                }
        const auto add = [&](const std::u16string& name, bool lexical) {
            const uint32_t r = next_++;
            max_ = std::max(max_, next_);
            floor_ = next_;
            Local l{r, lexical, lexical && consts.count(name) != 0};
            if (captured(name)) {
                if (top) {
                    l.slot = envSlot(name, true, l.is_const);   // in its dead zone from the start
                } else {
                    // A block's, seen by a closure: a scope of the block's own, made each
                    // time it's entered.
                    if (scope_env_.back() < 0) {
                        code_->needs_env = true;
                        code_->block_envs.emplace_back();
                        scope_env_.back() = static_cast<int>(code_->block_envs.size() - 1);
                    }
                    auto& list = code_->block_envs[static_cast<size_t>(scope_env_.back())];
                    l.slot = static_cast<int>(list.size());
                    l.env_depth = env_depth_ + 1;
                    list.push_back({name, true, l.is_const});
                }
            } else {
                emit(OpEmpty, {r});
            }
            scopes_.back()[name] = l;
        };
        if (names)
            for (const auto& name : *names) add(name, true);
        for (const Node* f : functions) add(f->str, false);
        if (scope_env_.back() >= 0) {
            emit(OpPushEnv, {static_cast<uint32_t>(scope_env_.back())});
            ++env_depth_;
        }
        for (Node* f : functions) {
            TempMark m(*this);
            const uint32_t t = temp();
            emit(OpClosure, {t, node(f)});
            initLocal(scopes_.back()[f->str], t);
        }
        return scope_env_.back();
    }
    // `popped`: its block scope was left already (a for-in/of's, entered each turn).
    void leaveLexical(bool popped = false) {
        if (scope_env_.back() >= 0 && !popped) {
            emit(OpPopEnv, {});
            --env_depth_;
        }
        scopes_.pop_back();
        scope_env_.pop_back();
    }
    // A for-in/of head's const names.
    void markConst(Node* n) {
        if (!(n->flags & kConst)) return;
        std::vector<std::u16string> names;
        patternNames(n->a, names);
        for (const auto& nm : names)
            if (auto it = scopes_.back().find(nm); it != scopes_.back().end()) it->second.is_const = true;
    }

    // ── Statements ──

    void site(Node* n) { emit(OpSite, {node(n)}); }

    void stmt(Node* n) {
        if (++depth_ > 400) fail("nested too deeply");
        struct Out {
            int& d;
            ~Out() { --d; }
        } out{depth_};
        TempMark mark(*this);
        switch (n->kind) {
            case N::Empty: case N::Debugger: return;
            case N::ExprStmt: {
                site(n);
                TempMark m(*this);
                (void)value(n->a, true);
                return;
            }
            case N::VarDecl: site(n); declare(n); return;
            case N::Return: {
                site(n);
                if (!n->a && finallies_.empty()) {
                    emit(OpReturnUndef, {});
                    return;
                }
                const uint32_t r = n->a ? value(n->a) : constUndefined();
                doReturn(r);
                return;
            }
            case N::If: {
                site(n);
                std::vector<uint32_t> to_else;
                condJump(n->a, false, to_else);
                stmt(n->b);
                if (n->c) {
                    const uint32_t to_end = jumpFwd(OpJump);
                    for (uint32_t at : to_else) patchHere(at);
                    stmt(n->c);
                    patchHere(to_end);
                } else {
                    for (uint32_t at : to_else) patchHere(at);
                }
                return;
            }
            case N::Block: {
                enterLexical(n->lexical, n->kids);
                for (Node* k : n->kids) stmt(k);
                leaveLexical();
                return;
            }
            case N::Throw: {
                site(n);
                emit(OpThrow, {value(n->a)});
                return;
            }
            case N::While: case N::DoWhile: case N::For: case N::ForIn: case N::ForOf: case N::Switch: loopLike(n, {}); return;
            case N::Labeled: {
                std::vector<std::u16string> labels{n->str};
                Node* body = n->a;
                while (body->kind == N::Labeled) {
                    labels.push_back(body->str);
                    body = body->a;
                }
                if (body->kind == N::While || body->kind == N::DoWhile || body->kind == N::For || body->kind == N::ForIn || body->kind == N::ForOf ||
                    body->kind == N::Switch) {
                    loopLike(body, labels);
                    return;
                }
                Target t;
                t.labels = labels;
                t.breakable = false;
                t.brk = newLabel();
                t.finally_depth = finallies_.size();
                t.env_depth = env_depth_;   // (a break leaves the scopes entered inside it, no more)
                targets_.push_back(t);
                stmt(body);
                targets_.pop_back();
                place(t.brk);
                return;
            }
            case N::Break: case N::Continue: site(n); jumpOut(n); return;
            case N::Try: tryStatement(n); return;
            case N::With: fail("with");
            case N::FunctionDecl:   // (made at its block's start: enterLexical)
                if (!info_->strict) fail("a function declared in a block");
                return;
            case N::ClassDecl: {
                site(n);
                const Local* l = findLocal(n->str);
                if (!l) fail("class name");
                const uint32_t t = temp();
                emit(OpClass, {t, node(n)});
                initLocal(*l, t);
                return;
            }
            default: fail("a statement the VM doesn't know");
        }
    }

    uint32_t constUndefined() {
        const uint32_t r = temp();
        emit(OpUndef, {r});
        return r;
    }

    // A declaration's value into its variable (out of its dead zone, for a let or const).
    void initLocal(const Local& l, uint32_t v) {
        if (l.slot >= 0) emit(OpInitCap, {capArg(l), v});
        else if (l.reg != v) emit(OpMov, {l.reg, v});
    }

    void declare(Node* n) {
        const bool lexical = (n->flags & (kLet | kConst)) != 0;
        for (Node* d : n->kids) {
            if (!d->a) fail("declaration");
            if (d->a->kind != N::Identifier) {
                if (!d->b) fail("pattern without a value");
                TempMark m(*this);
                const uint32_t v = valueTemp(d->b);
                bindPattern(d->a, v, lexical ? Bind::Let : Bind::Var);
                continue;
            }
            const Local* l = findLocal(d->a->str);
            if (!l) fail("declared name not found");
            TempMark m(*this);
            if (l->slot >= 0) {
                if (!d->b && !lexical) continue;
                const uint32_t t = temp();
                if (d->b) expr(d->b, t);
                else emit(OpUndef, {t});
                if (lexical) emit(OpInitCap, {capArg(*l), t});
                else emit(OpStoreCap, {capArg(*l), t, node(d->a)}), paramWritten(l, t);
                continue;
            }
            if (d->b) {
                expr(d->b, l->reg);
                paramWritten(l, l->reg);
            } else if (lexical) {
                emit(OpUndef, {l->reg});
            }
            // Past its declaration, in the same block, it's surely made: read straight from its
            // register, no dead zone to check (as a var). Not in a switch's cases, which can
            // be jumped into past it.
            if (lexical && !scopes_.empty()) {
                const size_t at = scopes_.size() - 1;
                if (auto it = scopes_[at].find(d->a->str); it != scopes_[at].end() && &it->second == l &&
                    std::find(switch_scopes_.begin(), switch_scopes_.end(), at) == switch_scopes_.end())
                    it->second.lexical = false;
            }
        }
    }
    std::vector<size_t> switch_scopes_;   // the scopes of the switches being compiled

    // Loops and switches: their breaks, continues, and labels.
    void loopLike(Node* n, std::vector<std::u16string> labels) {
        Target t;
        t.labels = std::move(labels);
        t.loop = n->kind != N::Switch;
        t.brk = newLabel();
        t.cont = t.loop ? newLabel() : nullptr;
        t.finally_depth = finallies_.size();
        t.env_depth = t.cont_env_depth = env_depth_;
        switch (n->kind) {
            case N::While: {
                site(n);
                Label* top = newLabel();
                place(top);
                {
                    std::vector<uint32_t> out;
                    condJump(n->a, false, out);
                    for (uint32_t at : out) patchTo(at, t.brk);
                }
                targets_.push_back(t);
                stmt(n->b);
                targets_.pop_back();
                place(t.cont);
                emit(OpLoop, {});
                patchTo(jumpFwd(OpJump), top);
                place(t.brk);
                return;
            }
            case N::DoWhile: {
                Label* top = newLabel();
                place(top);
                targets_.push_back(t);
                stmt(n->a);
                targets_.pop_back();
                place(t.cont);
                emit(OpLoop, {});
                {
                    std::vector<uint32_t> out;
                    condJump(n->b, true, out);
                    for (uint32_t at : out) patchTo(at, top);
                }
                place(t.brk);
                return;
            }
            case N::For: {
                site(n);
                const bool own = enterLexical(n->lexical, {n->a}) >= 0;
                t.env_depth = t.cont_env_depth = env_depth_;
                if (n->a) {
                    TempMark m(*this);
                    if (n->a->kind == N::VarDecl) declare(n->a);
                    else (void)value(n->a, true);
                }
                // Each turn its own copy of the loop's scope (closures made in one turn
                // keep that turn's values).
                if (own) emit(OpCopyEnv, {});
                Label* top = newLabel();
                place(top);
                if (n->b) {
                    std::vector<uint32_t> out;
                    condJump(n->b, false, out);
                    for (uint32_t at : out) patchTo(at, t.brk);
                }
                targets_.push_back(t);
                stmt(n->d);
                targets_.pop_back();
                place(t.cont);
                emit(OpLoop, {});
                if (own) emit(OpCopyEnv, {});
                if (n->c) {
                    TempMark m(*this);
                    (void)value(n->c, true);
                }
                patchTo(jumpFwd(OpJump), top);
                place(t.brk);
                leaveLexical();
                return;
            }
            case N::ForIn: {
                site(n);
                const uint32_t decl = n->flags & (kVar | kLet | kConst);
                if (n->a->kind != N::Identifier && decl == 0 && n->a->kind != N::Member && n->a->kind != N::ArrayPattern &&
                    n->a->kind != N::ObjectPattern)
                    fail("for-in target");
                // Its own scope for a let or const name, in its dead zone while the
                // subject is worked out.
                const int own = enterLexical(n->lexical, {});
                markConst(n);
                const uint32_t it = temp();
                floor_ = std::max(floor_, next_);   // (lives for the whole loop)
                {
                    TempMark m(*this);
                    emit(OpForInPrep, {it, value(n->b)});
                }
                // (Its scope, if it has one: the dead zone's while the subject was worked
                // out; then a new one each turn.)
                if (own >= 0) {
                    emit(OpPopEnv, {});
                    --env_depth_;
                }
                Label* top = newLabel();
                place(top);
                {
                    TempMark m(*this);
                    const uint32_t key = temp();
                    patchTo(jumpFwd(OpForInNext, {it, key}), t.brk);
                    if (own >= 0) {
                        emit(OpPushEnv, {static_cast<uint32_t>(own)});
                        ++env_depth_;
                    }
                    t.cont_env_depth = env_depth_;
                    bindPattern(n->a, key, (decl & (kLet | kConst)) ? Bind::Let : decl ? Bind::Var : Bind::Assign);
                }
                targets_.push_back(t);
                stmt(n->c);
                targets_.pop_back();
                place(t.cont);
                if (own >= 0) {
                    emit(OpPopEnv, {});
                    --env_depth_;
                }
                emit(OpLoop, {});
                patchTo(jumpFwd(OpJump), top);
                place(t.brk);
                leaveLexical(true);
                return;
            }
            case N::ForOf: {
                site(n);
                if (n->flags & kAwait) fail("for await");
                const uint32_t decl = n->flags & (kVar | kLet | kConst);
                const int own = enterLexical(n->lexical, {});
                markConst(n);
                const uint32_t it = temp();
                floor_ = std::max(floor_, next_);
                {
                    TempMark m(*this);
                    emit(OpIterGet, {it, value(n->b)});
                }
                if (own >= 0) {
                    emit(OpPopEnv, {});
                    --env_depth_;
                }
                // The loop inside a finally that closes the iterator when it's left early
                // (a break, a return, a throw); a break's target is past the finally.
                t.finally_depth = finallies_.size();
                t.cont_depth = t.finally_depth + 1;
                Finally* fin = beginFinally();
                const uint32_t start = here();
                Label* exhausted = newLabel();
                Label* top = newLabel();
                place(top);
                {
                    TempMark m(*this);
                    const uint32_t v = temp();
                    patchTo(jumpFwd(OpIterNext, {it, v}), exhausted);
                    if (own >= 0) {
                        emit(OpPushEnv, {static_cast<uint32_t>(own)});
                        ++env_depth_;
                    }
                    t.cont_env_depth = env_depth_;
                    bindPattern(n->a, v, (decl & (kLet | kConst)) ? Bind::Let : decl ? Bind::Var : Bind::Assign);
                }
                targets_.push_back(t);
                stmt(n->c);
                targets_.pop_back();
                place(t.cont);
                if (own >= 0) {
                    emit(OpPopEnv, {});
                    --env_depth_;
                }
                emit(OpLoop, {});
                patchTo(jumpFwd(OpJump), top);
                place(exhausted);
                const uint32_t end = here();
                finishFinally(fin, start, end, [&] { emit(OpIterCloseFin, {it, fin->kind_reg}); });
                place(t.brk);
                leaveLexical(true);
                return;
            }
            case N::Switch: {
                site(n);
                const uint32_t d = temp();
                floor_ = std::max(floor_, next_);
                expr(n->a, d);
                std::vector<Node*> all;
                for (Node* c : n->kids) all.insert(all.end(), c->kids.begin(), c->kids.end());
                enterLexical(n->lexical, all);
                switch_scopes_.push_back(scopes_.size() - 1);
                struct Popped {
                    std::vector<size_t>& v;
                    ~Popped() { v.pop_back(); }
                } popped{switch_scopes_};
                t.env_depth = env_depth_;   // (its break target is inside its scope, left after)
                std::vector<Label*> bodies;
                for (size_t i = 0; i < n->kids.size(); ++i) bodies.push_back(newLabel());
                for (size_t i = 0; i < n->kids.size(); ++i) {
                    Node* c = n->kids[i];
                    if (!c->a) continue;
                    TempMark m(*this);
                    if (smallInt(c->a)) {
                        patchTo(jumpFwd(OpJIStrictEqT, {d, static_cast<uint32_t>(static_cast<int32_t>(c->a->number))}), bodies[i]);
                    } else {
                        const uint32_t v = value(c->a);
                        patchTo(jumpFwd(OpJRStrictEqT, {d, v}), bodies[i]);
                    }
                }
                Label* none = t.brk;
                for (size_t i = 0; i < n->kids.size(); ++i)
                    if (!n->kids[i]->a) none = bodies[i];
                patchTo(jumpFwd(OpJump), none);
                targets_.push_back(t);
                for (size_t i = 0; i < n->kids.size(); ++i) {
                    place(bodies[i]);
                    for (Node* s : n->kids[i]->kids) stmt(s);
                }
                targets_.pop_back();
                place(t.brk);
                leaveLexical();
                return;
            }
            default: fail("loop");
        }
    }

    // break and continue: to their target, through any finally blocks on the way.
    void jumpOut(Node* n) {
        const bool is_break = n->kind == N::Break;
        Target* t = nullptr;
        for (size_t i = targets_.size(); i-- > 0;) {
            Target& c = targets_[i];
            if (n->str.empty()) {
                if (is_break ? c.breakable : c.loop) {
                    t = &c;
                    break;
                }
            } else if (std::find(c.labels.begin(), c.labels.end(), n->str) != c.labels.end()) {
                if (!is_break && !c.loop) fail("continue to a non-loop");
                t = &c;
                break;
            }
        }
        if (!t) fail("break or continue target");
        Label* dest = is_break ? t->brk : t->cont;
        const size_t depth = !is_break && t->cont_depth != SIZE_MAX ? t->cont_depth : t->finally_depth;
        const uint32_t dest_env = is_break ? t->env_depth : t->cont_env_depth;
        if (finallies_.size() == depth) {
            popEnvsKeep(dest_env);
            patchTo(jumpFwd(OpJump), dest);
            return;
        }
        // The chain from the outermost crossed finally inward: each stub hands on to the next.
        int next_kind = -1;
        Finally* next_f = nullptr;
        for (size_t i = depth; i < finallies_.size(); ++i) {
            Finally* f = finallies_[i];
            Stub s;
            if (next_f) {
                s.next_finally = next_f;
                s.next_kind_reg = next_f->kind_reg;
                s.next_kind = next_kind;
                s.pops = f->env_depth - next_f->env_depth;
            } else {
                s.target_label = dest;
                s.pops = f->env_depth - dest_env;
            }
            stubs_.push_back(s);
            next_kind = kFinJumps + static_cast<int>(stubs_.size() - 1);
            next_f = f;
        }
        // next_f is now the innermost finally, next_kind its kind.
        popEnvsKeep(next_f->env_depth);
        emit(OpInt, {next_f->kind_reg, static_cast<uint32_t>(next_kind)});
        next_f->starts.push_back(jumpFwd(OpJump));
    }

    void doReturn(uint32_t r) {
        if (finallies_.empty()) {
            emit(OpReturn, {r});
            return;
        }
        Finally* f = finallies_.back();
        popEnvsKeep(f->env_depth);
        emit(OpMov, {f->val_reg, r});
        emit(OpInt, {f->kind_reg, kFinReturn});
        f->starts.push_back(jumpFwd(OpJump));
    }

    Finally* beginFinally() {
        Finally* fin = new Finally;
        owned_finallies_.emplace_back(fin);
        fin->kind_reg = temp();
        fin->val_reg = temp();
        fin->env_depth = env_depth_;
        floor_ = std::max(floor_, next_);
        finallies_.push_back(fin);
        return fin;
    }
    // The finally's code after the region it guards [start, end): reached normally (the
    // code falls through to here), by a throw in the region, or by a jump to its start.
    template <typename Body>
    void finishFinally(Finally* fin, uint32_t start, uint32_t end, Body&& body) {
        finallies_.pop_back();
        // Leaving normally: through the finally with nothing pending.
        emit(OpInt, {fin->kind_reg, kFinNormal});
        const uint32_t to_fin = jumpFwd(OpJump);
        // A throw in the region: kept, through the finally, thrown again.
        const uint32_t throw_entry = here();
        emit(OpInt, {fin->kind_reg, kFinThrow});
        patchHere(to_fin);
        fin->start = here();
        {
            VmCode::Handler h{start, end, throw_entry, fin->val_reg, fin->env_depth};
            h.is_finally = true;
            h.kind_reg = fin->kind_reg;
            h.fin_start = fin->start;
            code_->handlers.push_back(h);
        }
        for (uint32_t s : fin->starts) code_->ops[s] = fin->start;
        fin->starts.clear();
        body();
        // Then on: as it was leaving. A return or jump out goes on through any outer
        // finally (the stubs for jumps were made with that one in mind).
        Finally* outer = finallies_.empty() ? nullptr : finallies_.back();
        if (outer) {
            emit(OpEndFinally, {fin->kind_reg, fin->val_reg, outer->kind_reg, outer->val_reg});
            outer->starts.push_back(here());
            code_->ops.push_back(kNone);
            code_->ops.push_back(fin->env_depth - outer->env_depth);
        } else {
            emit(OpEndFinally, {fin->kind_reg, fin->val_reg, kNone, kNone, kNone, 0});
        }
    }

    void tryStatement(Node* n) {
        Finally* fin = n->d ? beginFinally() : nullptr;
        const uint32_t try_start = here();
        stmt(n->a);
        uint32_t to_after = jumpFwd(OpJump);   // past the catch
        const uint32_t try_end = here();
        uint32_t catch_end = try_end;
        if (n->c) {
            const uint32_t exc = temp();
            floor_ = std::max(floor_, next_);
            const uint32_t handler = here();
            if (n->b && n->b->kind == N::Identifier && !captured(n->b->str)) {
                scopes_.emplace_back();
                scope_env_.push_back(-1);
                scopes_.back()[n->b->str] = Local{exc, false, false};
            } else if (n->b) {
                // A pattern, or a name a closure sees: its names in a scope of their own,
                // bound from the exception.
                std::vector<std::u16string> names;
                patternNames(n->b, names);
                enterLexical(&names, {});
                bindPattern(n->b, exc, Bind::Let);
            }
            stmt(n->c);
            if (n->b) leaveLexical();
            code_->handlers.push_back({try_start, try_end, handler, exc, env_depth_});
            catch_end = here();
        }
        patchHere(to_after);
        if (fin) finishFinally(fin, try_start, catch_end, [&] { stmt(n->d); });
    }

    // ── Patterns ──

    enum class Bind { Let, Var, Assign };   // a let/const/param declaration, a var, an assignment

    // An array pattern's item that's a name (or nothing), its default a plain value.
    static bool simpleItem(const Node* k) {
        if (!k) return true;
        if (k->kind == N::AssignPattern)
            return k->a->kind == N::Identifier && (k->b->kind == N::Number || k->b->kind == N::String || k->b->kind == N::Boolean || k->b->kind == N::Null);
        return k->kind == N::Identifier;
    }

    static void patternNames(Node* p, std::vector<std::u16string>& out) {
        if (!p) return;
        switch (p->kind) {
            case N::Identifier: out.push_back(p->str); return;
            case N::AssignPattern: case N::Rest: patternNames(p->a, out); return;
            case N::ArrayPattern: for (Node* k : p->kids) patternNames(k, out); return;
            case N::ObjectPattern:
                for (Node* k : p->kids) patternNames(k->kind == N::PatternProperty ? k->b : k->a, out);
                return;
            default: return;
        }
    }

    // A value (in register v) into a pattern's names, as a declaration or an assignment.
    void bindPattern(Node* p, uint32_t v, Bind mode) {
        if (++depth_ > 400) fail("nested too deeply");
        struct Out {
            int& d;
            ~Out() { --d; }
        } out{depth_};
        TempMark m(*this);
        switch (p->kind) {
            case N::Identifier: {
                if (mode == Bind::Let) {
                    const Local* l = findLocal(p->str);
                    if (!l) fail("pattern name");
                    initLocal(*l, v);
                } else {
                    storeName(p, v);
                }
                return;
            }
            case N::Member: {
                if (mode != Bind::Assign) fail("member in a declaration pattern");
                assignTo(p, v);
                return;
            }
            case N::AssignPattern: {
                const uint32_t x = temp();
                emit(OpMov, {x, v});
                const uint32_t skip = jumpFwd(OpJumpIfNotUndef, {x});
                expr(p->b, x);
                patchHere(skip);
                bindPattern(p->a, x, mode);
                return;
            }
            case N::ArrayPattern: {
                // Of a plain array (`const [a, setA] = useState()`), into names: its items
                // straight, no iterator made. (Names and simple defaults: nothing that
                // could change the array on the way, nor tell.)
                uint32_t rest = kNone;
                if (mode != Bind::Assign && !p->kids.empty() && p->kids.size() <= 8 && std::all_of(p->kids.begin(), p->kids.end(), simpleItem)) {
                    TempMark m(*this);
                    const auto many = static_cast<uint32_t>(p->kids.size());
                    const uint32_t first = next_;
                    for (uint32_t i = 0; i < many; ++i) (void)temp();
                    const uint32_t slow = jumpFwd(OpTakeItems, {first, v, many});
                    for (uint32_t i = 0; i < many; ++i) {
                        Node* k = p->kids[i];
                        if (!k) continue;
                        if (k->kind == N::AssignPattern) {
                            const uint32_t skip = jumpFwd(OpJumpIfNotUndef, {first + i});
                            expr(k->b, first + i);
                            patchHere(skip);
                            k = k->a;
                        }
                        bindPattern(k, first + i, mode);
                    }
                    rest = jumpFwd(OpJump);
                    patchHere(slow);
                }
                struct Rest {
                    Compiler& c;
                    uint32_t at;
                    ~Rest() { if (at != kNone) c.patchHere(at); }
                } to_rest{*this, rest};
                const uint32_t it = temp();
                floor_ = std::max(floor_, next_);   // (lives through the pattern)
                emit(OpIterGet, {it, v});
                // Read inside a finally that closes it however the reading ends: normally,
                // by a throw (its own errors dropped), or by a generator's return() at a
                // yield in a default or a target.
                Finally* fin = beginFinally();
                const uint32_t start = here();
                for (Node* k : p->kids) {
                    TempMark e(*this);
                    if (k && k->kind == N::Rest) {
                        Node* target = k->a;
                        uint32_t base = kNone, key = kNone;
                        if (mode == Bind::Assign && target->kind == N::Member) memberRef(target, base, key);
                        const uint32_t x = temp();
                        emit(OpIterRest, {x, it});
                        if (base != kNone) setMember(target, base, key, x);
                        else bindPattern(target, x, mode);
                        break;
                    }
                    Node* target = k;
                    Node* dflt = nullptr;
                    if (k && k->kind == N::AssignPattern) {
                        target = k->a;
                        dflt = k->b;
                    }
                    // An assignment's member target: its reference before the value (as the
                    // tree-walker orders it).
                    uint32_t base = kNone, key = kNone;
                    if (mode == Bind::Assign && target && target->kind == N::Member) memberRef(target, base, key);
                    const uint32_t x = temp();
                    emit(OpIterValue, {x, it});
                    if (!target) continue;
                    if (dflt) {
                        const uint32_t skip = jumpFwd(OpJumpIfNotUndef, {x});
                        expr(dflt, x);
                        patchHere(skip);
                    }
                    if (base != kNone) setMember(target, base, key, x);
                    else bindPattern(target, x, mode);
                }
                const uint32_t end = here();
                finishFinally(fin, start, end, [&] { emit(OpIterCloseFin, {it, fin->kind_reg}); });
                return;
            }
            case N::ObjectPattern: {
                emit(OpCheckObjectCoercible, {v});
                uint32_t used = kNone;
                for (Node* k : p->kids)
                    if (k->kind == N::Rest) {
                        used = temp();
                        emit(OpArrayNew, {used});
                    }
                for (Node* k : p->kids) {
                    TempMark e(*this);
                    if (k->kind == N::Rest) {
                        const uint32_t x = temp();
                        emit(OpObjRest, {x, v, used});
                        bindPattern(k->a, x, mode);
                        break;
                    }
                    if (k->kind != N::PatternProperty) fail("object pattern part");
                    const uint32_t x = temp();
                    if (k->flags & kComputed) {
                        const uint32_t key = temp();
                        expr(k->a, key);
                        if (used != kNone) emit(OpArrayPush, {used, key});
                        emit(OpGetElem, {x, v, key});
                    } else {
                        if (used != kNone) {
                            const uint32_t key = temp();
                            emit(OpConst, {key, constant(Value::string(k->str))});
                            emit(OpArrayPush, {used, key});
                        }
                        emit(OpGetNamed, {x, v, node(k)});
                    }
                    bindPattern(k->b, x, mode);
                }
                return;
            }
            default: fail("pattern");
        }
    }
    // A member target's object and key (computed), worked out now.
    void memberRef(Node* t, uint32_t& base, uint32_t& key) {
        if (t->a->kind == N::Super) fail("super");
        base = temp();
        expr(t->a, base);
        if (t->flags & kComputed) {
            key = temp();
            expr(t->b, key);
        }
    }
    void setMember(Node* t, uint32_t base, uint32_t key, uint32_t v) {
        if (key != kNone) emit(OpSetElem, {base, key, v});
        else emit(OpSetNamed, {base, node(t), v});
    }

    // ── Expressions ──

    // Whether evaluating it may assign a variable (then a variable read before it is
    // copied first, not read later from its register).
    bool assigns(Node* n) {
        if (!n) return false;
        if (auto it = assigns_.find(n); it != assigns_.end()) return it->second;
        bool r = n->kind == N::Assign || n->kind == N::Update ||
                 (n->kind == N::Unary && n->op == Op::Delete);
        if (!r) r = assigns(n->a) || assigns(n->b) || assigns(n->c) || assigns(n->d);
        if (!r)
            for (Node* k : n->kids)
                if (assigns(k)) {
                    r = true;
                    break;
                }
        assigns_[n] = r;
        return r;
    }

    // A register holding n's value: a variable's own when it's that (and nothing after it
    // in `later` may change it first), else a new temporary.
    uint32_t value(Node* n, bool discard = false, std::initializer_list<Node*> later = {}) {
        if (n->kind == N::Identifier) {
            if (const Local* l = findLocal(n->str); l && !l->lexical && l->slot < 0) {
                bool safe = true;
                for (Node* k : later)
                    if (assigns(k)) safe = false;
                if (safe) return l->reg;
            }
        }
        (void)discard;
        const uint32_t r = temp();
        expr(n, r);
        return r;
    }
    uint32_t valueTemp(Node* n) {
        const uint32_t r = temp();
        expr(n, r);
        return r;
    }

    void expr(Node* n, uint32_t dst) {
        if (++depth_ > 400) fail("nested too deeply");
        struct Out {
            int& d;
            ~Out() { --d; }
        } out{depth_};
        switch (n->kind) {
            case N::Number: emitNumber(dst, n->number); return;
            case N::String: emit(OpConst, {dst, constant(Value::string(n->str))}); return;
            case N::Boolean: emit((n->flags & 1) ? OpTrue : OpFalse, {dst}); return;
            case N::Null: emit(OpNull, {dst}); return;
            case N::Undefined: emit(OpUndef, {dst}); return;
            case N::BigInt: {
                const auto b = bigint::parseLiteral(n->str);
                if (!b) fail("bigint literal");
                emit(OpConst, {dst, constant(Value::bigint(JSString::make(bigint::encode(*b))))});
                return;
            }
            case N::Identifier: loadName(n, dst); return;
            case N::This: emit(OpLoadThis, {dst}); return;
            case N::Template: {
                TempMark m(*this);
                std::vector<Node*> subs;
                for (size_t i = 1; i < n->kids.size(); i += 2) subs.push_back(n->kids[i]);
                const uint32_t start = next_;
                for (size_t i = 0; i < subs.size(); ++i) (void)temp();
                for (size_t i = 0; i < subs.size(); ++i) expr(subs[i], start + static_cast<uint32_t>(i));
                emit(OpTemplate, {dst, node(n), start});
                return;
            }
            case N::Regex: emit(OpRegex, {dst, node(n)}); return;
            case N::Array: arrayLiteral(n, dst); return;
            case N::Object: objectLiteral(n, dst); return;
            case N::Unary: unary(n, dst); return;
            case N::Update: update(n, dst); return;
            case N::Assign: assign(n, dst); return;
            case N::Conditional: {
                TempMark m(*this);
                std::vector<uint32_t> to_else;
                condJump(n->a, false, to_else);
                expr(n->b, dst);
                const uint32_t to_end = jumpFwd(OpJump);
                for (uint32_t at : to_else) patchHere(at);
                expr(n->c, dst);
                patchHere(to_end);
                return;
            }
            case N::Sequence: {
                for (size_t i = 0; i + 1 < n->kids.size(); ++i) {
                    TempMark m(*this);
                    (void)value(n->kids[i], true);
                }
                expr(n->kids.back(), dst);
                return;
            }
            case N::Logical: {
                // The left side into dst, kept if it decides; else the right side there.
                // (Not straight into a variable's register: the right side may read it.)
                if (dst < floor_) {
                    TempMark m(*this);
                    const uint32_t t = temp();
                    expr(n, t);
                    emit(OpMov, {dst, t});
                    return;
                }
                expr(n->a, dst);
                uint32_t skip;
                if (n->op == Op::And) skip = jumpFwd(OpJumpIfFalse, {dst});
                else if (n->op == Op::Or) skip = jumpFwd(OpJumpIfTrue, {dst});
                else {
                    const uint32_t take = jumpFwd(OpJumpIfNullish, {dst});
                    skip = jumpFwd(OpJump);
                    patchHere(take);
                }
                {
                    TempMark m(*this);
                    expr(n->b, dst);
                }
                patchHere(skip);
                return;
            }
            case N::Binary: {
                TempMark m(*this);
                if (Node* of = nullptr; const uint32_t k = typeIs(n, of)) {
                    const uint32_t s = value(of);
                    emit(OpTypeIs, {dst, s, k - 1});
                    return;
                }
                const uint32_t l = value(n->a, false, {n->b});
                binWith(dst, l, n->b, n->op);
                return;
            }
            case N::Member: {
                TempMark m(*this);
                if (n->a->kind == N::Super) {
                    if (n->flags & kComputed) emit(OpLoadThis, {temp()});   // (this first: super[super()] throws)
                    const uint32_t k = (n->flags & kComputed) ? value(n->b) : kNone;
                    emit(OpSuperGet, {dst, node(n), k});
                    return;
                }
                if (const Local* args = (n->flags & kOptional) ? nullptr : laterArguments(n->a)) {
                    if (n->flags & kComputed) {
                        const uint32_t k = value(n->b);
                        emit(OpArgElem, {dst, args->reg, k});
                        return;
                    }
                    if (n->str == u"length") {
                        emit(OpArgLen, {dst, args->reg});
                        return;
                    }
                }
                const uint32_t o = value(n->a, false, {n->b});
                if (n->flags & kOptional) shortIfNullish(o);
                if (n->flags & kComputed) {
                    const uint32_t k = value(n->b);
                    emit(OpGetElem, {dst, o, k});
                } else {
                    emit(OpGetNamed, {dst, o, node(n)});
                }
                return;
            }
            case N::OptionalChain: {
                Label* saved = short_;
                Label* sc = newLabel();
                short_ = sc;
                expr(n->a, dst);
                short_ = saved;
                const uint32_t to_end = jumpFwd(OpJump);
                place(sc);
                emit(OpUndef, {dst});
                patchHere(to_end);
                return;
            }
            case N::Call: case N::TaggedTemplate: call(n, dst); return;
            case N::New: {
                TempMark m(*this);
                const uint32_t fn = value(n->a, false, {});
                const uint32_t fn_kept = assignsAny(n->kids) ? copyOf(fn) : fn;
                if (hasSpread(n->kids)) {
                    emit(OpNewSpread, {dst, fn_kept, spreadArray(n->kids), callSite(n)});
                    return;
                }
                const uint32_t start = next_;
                for (size_t i = 0; i < n->kids.size(); ++i) (void)temp();
                for (size_t i = 0; i < n->kids.size(); ++i) expr(n->kids[i], start + static_cast<uint32_t>(i));
                emit(OpNew, {dst, fn_kept, start, static_cast<uint32_t>(n->kids.size()), callSite(n)});
                return;
            }
            case N::FunctionExpr: case N::Arrow: emit(OpClosure, {dst, node(n)}); return;
            case N::ClassExpr: emit(OpClass, {dst, node(n)}); return;
            case N::NewTarget: emit(OpNewTarget, {dst}); return;
            case N::Super: fail("super");
            case N::Yield: {
                TempMark m(*this);
                const uint32_t v = n->a ? value(n->a) : constUndefined();
                emit((n->flags & kSpreadProp) ? OpYieldStar : OpYield, {dst, v});
                return;
            }
            case N::Await: {
                TempMark m(*this);
                emit(OpAwait, {dst, value(n->a)});
                return;
            }
            case N::ImportCall: {
                TempMark m(*this);
                emit(OpImport, {dst, value(n->a)});
                return;
            }
            case N::ImportMeta: emit(OpImport, {dst, kNone}); return;
            default: fail("an expression the VM doesn't know");
        }
    }

    // A binary operator: its own instruction for the usual ones (two numbers worked out
    // in place), OpBin for the rest.
    // ── Conditions ──
    // Code that jumps when `c` is `when` (truthy or falsy) and goes on otherwise: the
    // jumps' target operands go in `out`. A comparison jumps as it compares; ! and
    // && / || become jumps, not booleans.
    static bool smallInt(const Node* b) {
        return b->kind == N::Number && b->number == std::trunc(b->number) && std::abs(b->number) < 2147483648.0 &&
               !(b->number == 0 && std::signbit(b->number));
    }
    void condJump(Node* c, bool when, std::vector<uint32_t>& out) {
        if (c->kind == N::Unary && c->op == Op::Not) {
            condJump(c->a, !when, out);
            return;
        }
        if (c->kind == N::Logical && (c->op == Op::And || c->op == Op::Or)) {
            // a && b is falsy if either is; a || b truthy if either is.
            const bool either = (c->op == Op::And) != when;
            if (either) {
                condJump(c->a, when, out);
                condJump(c->b, when, out);
            } else {
                std::vector<uint32_t> past;
                condJump(c->a, !when, past);
                condJump(c->b, when, out);
                for (uint32_t at : past) patchHere(at);
            }
            return;
        }
        TempMark m(*this);
        if (c->kind == N::Binary && (c->op == Op::Eq || c->op == Op::Ne) && c->b->kind == N::Null) {
            const uint32_t a = value(c->a);
            const bool nullish = when == (c->op == Op::Eq);
            out.push_back(jumpFwd(nullish ? OpJumpIfNullish : OpJumpIfNotNullish, {a}));
            return;
        }
        if (c->kind == N::Binary && (c->op == Op::StrictEq || c->op == Op::StrictNe) && c->b->kind == N::Null) {
            const uint32_t a = value(c->a);
            const bool is_null = when == (c->op == Op::StrictEq);
            out.push_back(jumpFwd(is_null ? OpJumpIfNull : OpJumpIfNotNull, {a}));
            return;
        }
        if (Node* of = nullptr; const uint32_t k = typeIs(c, of)) {
            const uint32_t s = value(of);
            const uint32_t is = temp();
            emit(OpTypeIs, {is, s, k - 1});
            out.push_back(jumpFwd(when ? OpJumpIfTrue : OpJumpIfFalse, {is}));
            return;
        }
        if (c->kind == N::Binary) {
            int which = -1;
            bool sense = when;
            switch (c->op) {
                case Op::StrictEq: which = 0; break;
                case Op::StrictNe: which = 0; sense = !when; break;
                case Op::Lt: which = 1; break;
                case Op::Le: which = 2; break;
                case Op::Gt: which = 3; break;
                case Op::Ge: which = 4; break;
                default: break;
            }
            if (which >= 0) {
                const uint32_t a = value(c->a, false, {c->b});
                const bool imm = smallInt(c->b);
                const uint32_t b = imm ? static_cast<uint32_t>(static_cast<int32_t>(c->b->number)) : value(c->b);
                const uint32_t first = imm ? OpJIStrictEqT : OpJRStrictEqT;
                out.push_back(jumpFwd(static_cast<Opc>(first + which * 2 + (sense ? 0 : 1)), {a, b}));
                return;
            }
        }
        const uint32_t v = value(c);
        out.push_back(jumpFwd(when ? OpJumpIfTrue : OpJumpIfFalse, {v}));
    }

    // typeof x === `name` (or ==, !==, !=; either way round; x not a name from outside,
    // which may not be there at all): OpTypeIs's k plus one, and x. 0: not that.
    uint32_t typeIs(Node* c, Node*& of) {
        if (c->kind != N::Binary || (c->op != Op::StrictEq && c->op != Op::Eq && c->op != Op::StrictNe && c->op != Op::Ne)) return 0;
        Node* t = c->a;
        Node* s = c->b;
        if (t->kind != N::Unary || t->op != Op::TypeOf) std::swap(t, s);
        if (t->kind != N::Unary || t->op != Op::TypeOf || s->kind != N::String) return 0;
        if (t->a->kind == N::Identifier && !findLocal(t->a->str)) return 0;
        static constexpr const char16_t* kNames[] = {u"undefined", u"object", u"boolean", u"number", u"string", u"symbol", u"bigint", u"function"};
        for (uint32_t i = 0; i < 8; ++i)
            if (s->str == kNames[i]) {
                of = t->a;
                return 1 + (i | (c->op == Op::StrictNe || c->op == Op::Ne ? 8u : 0u));
            }
        return 0;
    }
    // a OP b, b an expression: a small whole number goes in the instruction.
    void binWith(uint32_t d, uint32_t a, Node* b, Op op) {
        if (b->kind == N::Number && b->number == std::trunc(b->number) && std::abs(b->number) < 2147483648.0 &&
            !(b->number == 0 && std::signbit(b->number))) {
            Opc c = OpCount;
            switch (op) {
                case Op::Add: c = OpIAdd; break;
                case Op::Sub: c = OpISub; break;
                case Op::BitAnd: c = OpIBitAnd; break;
                case Op::BitOr: c = OpIBitOr; break;
                case Op::BitXor: c = OpIBitXor; break;
                case Op::Shl: c = OpIShl; break;
                case Op::Shr: c = OpIShr; break;
                case Op::UShr: c = OpIUShr; break;
                case Op::Lt: c = OpILt; break;
                case Op::Gt: c = OpIGt; break;
                case Op::Le: c = OpILe; break;
                case Op::Ge: c = OpIGe; break;
                case Op::StrictEq: c = OpIStrictEq; break;
                case Op::StrictNe: c = OpIStrictNe; break;
                case Op::Mod: c = OpIMod; break;
                default: break;
            }
            if (c != OpCount) {
                emit(c, {d, a, static_cast<uint32_t>(static_cast<int32_t>(b->number)), static_cast<uint32_t>(op)});
                return;
            }
        }
        const uint32_t r = value(b);
        emitBin(d, a, r, op);
    }

    void emitBin(uint32_t d, uint32_t a, uint32_t b, Op op) {
        Opc c = OpBin;
        switch (op) {
            case Op::Add: c = OpBAdd; break;
            case Op::Sub: c = OpBSub; break;
            case Op::Mul: c = OpBMul; break;
            case Op::BitAnd: c = OpBBitAnd; break;
            case Op::BitOr: c = OpBBitOr; break;
            case Op::BitXor: c = OpBBitXor; break;
            case Op::Shl: c = OpBShl; break;
            case Op::Shr: c = OpBShr; break;
            case Op::UShr: c = OpBUShr; break;
            case Op::Lt: c = OpBLt; break;
            case Op::Gt: c = OpBGt; break;
            case Op::Le: c = OpBLe; break;
            case Op::Ge: c = OpBGe; break;
            case Op::StrictEq: c = OpBStrictEq; break;
            case Op::StrictNe: c = OpBStrictNe; break;
            case Op::Div: c = OpBDiv; break;
            case Op::Mod: c = OpBMod; break;
            case Op::Eq: c = OpBEq; break;
            case Op::Ne: c = OpBNe; break;
            default: break;
        }
        emit(c, {d, a, b, static_cast<uint32_t>(op)});
    }

    bool assignsAny(const std::vector<Node*>& ks) {
        for (Node* k : ks)
            if (assigns(k)) return true;
        return false;
    }
    static bool hasSpread(const std::vector<Node*>& ks) {
        for (Node* k : ks)
            if (k->kind == N::Spread) return true;
        return false;
    }
    uint32_t copyOf(uint32_t r) {
        const uint32_t t = temp();
        emit(OpMov, {t, r});
        return t;
    }

    void emitNumber(uint32_t dst, double d) {
        if (d >= 0 && d < 1e9 && d == std::floor(d) && !(d == 0 && std::signbit(d))) emit(OpInt, {dst, static_cast<uint32_t>(d)});
        else emit(OpConst, {dst, constant(Value::number(d))});
    }

    void shortIfNullish(uint32_t r) {
        if (!short_) fail("optional link outside a chain");
        patchTo(jumpFwd(OpJumpIfNullish, {r}), short_);
    }

    void loadName(Node* n, uint32_t dst) {
        if (const Local* l = findLocal(n->str)) {
            if (l->slot >= 0) emit(OpLoadCap, {dst, capArg(*l), node(n)});
            else if (l->lexical) emit(OpLoadLex, {dst, l->reg, node(n)});
            else if (l->reg != dst) emit(OpMov, {dst, l->reg});
            return;
        }
        if (n->str == u"arguments" && !info_->arrow) fail("arguments");
        emit(OpLoadFree, {dst, node(n)});
    }

    // A value into a name or a member: a for-in's key, an assignment's target.
    void assignTo(Node* t, uint32_t v) {
        if (t->kind == N::Identifier) {
            storeName(t, v);
            return;
        }
        if (t->kind == N::Member) {
            TempMark m(*this);
            if (t->a->kind == N::Super) {
                const uint32_t k = (t->flags & kComputed) ? value(t->b) : kNone;
                emit(OpSuperSet, {node(t), k, v});
                return;
            }
            const uint32_t o = value(t->a);
            if (t->flags & kComputed) emit(OpSetElem, {o, value(t->b), v});
            else emit(OpSetNamed, {o, node(t), v});
            return;
        }
        fail("assignment pattern");
    }

    void storeName(Node* t, uint32_t v) {
        if (const Local* l = findLocal(t->str)) {
            if (l->slot >= 0) {
                if (l->is_const) {
                    const uint32_t x = temp();
                    emit(OpLoadCap, {x, capArg(*l), node(t)});   // (its dead zone first)
                    emit(OpThrowConst, {node(t)});
                    return;
                }
                emit(OpStoreCap, {capArg(*l), v, node(t)});
                paramWritten(l, v);
                return;
            }
            if (l->is_const) {
                emit(OpCheckLex, {l->reg, node(t)});
                emit(OpThrowConst, {node(t)});
                return;
            }
            if (l->lexical) emit(OpCheckLex, {l->reg, node(t)});
            if (l->reg != v) emit(OpMov, {l->reg, v});
            paramWritten(l, v);
            return;
        }
        if (t->str == u"arguments" && !info_->arrow) fail("arguments");
        emit(OpStoreFree, {node(t), v});
    }

    void assign(Node* n, uint32_t dst) {
        assignWhat(n, dst);
        argumentsWritten(n->a);
    }
    void assignWhat(Node* n, uint32_t dst) {
        Node* t = n->a;
        if (n->op == Op::None && (t->kind == N::ArrayPattern || t->kind == N::ObjectPattern)) {
            TempMark m(*this);
            const uint32_t v = valueTemp(n->b);
            bindPattern(t, v, Bind::Assign);
            emit(OpMov, {dst, v});
            return;
        }
        if (t->kind != N::Identifier && t->kind != N::Member) fail("assignment pattern");
        if (t->kind == N::Member && t->a->kind == N::Super) {
            if (n->op != Op::None) fail("compound assignment to super.x");
            TempMark m(*this);
            if (t->flags & kComputed) emit(OpLoadThis, {temp()});   // (this first: super[super()] = 0 throws)
            const uint32_t k = (t->flags & kComputed) ? value(t->b, false, {n->b}) : kNone;
            const uint32_t kk = k != kNone && assigns(n->b) ? copyOf(k) : k;
            expr(n->b, dst);
            emit(OpSuperSet, {node(t), kk, dst});
            return;
        }
        TempMark m(*this);
        if (n->op == Op::None) {
            if (t->kind == N::Identifier) {
                expr(n->b, dst);
                storeName(t, dst);
                return;
            }
            const uint32_t o = value(t->a, false, {t->b, n->b});
            if (t->flags & kComputed) {
                const uint32_t k = value(t->b, false, {n->b});
                expr(n->b, dst);
                emit(OpSetElem, {o, k, dst});
            } else {
                expr(n->b, dst);
                emit(OpSetNamed, {o, node(t), dst});
            }
            return;
        }
        const bool logical = n->op == Op::And || n->op == Op::Or || n->op == Op::Nullish;
        if (t->kind == N::Identifier) {
            const Local* l = findLocal(t->str);
            if (l && l->slot >= 0 && !l->is_const && n->op == Op::Add) {
                const uint32_t old = temp();
                emit(OpLoadCap, {old, capArg(*l), node(t)});
                const uint32_t r = value(n->b);
                emit(OpAppendCap, {dst, capArg(*l), old, r});
                paramWritten(l, dst);
                return;
            }
            if (l && !l->lexical && l->slot < 0 && !logical) {
                if (n->op == Op::Add && !assigns(n->b)) {
                    const uint32_t r = value(n->b);
                    emit(OpAddInPlace, {l->reg, r});
                } else {
                    const uint32_t old = copyOf(l->reg);
                    binWith(l->reg, old, n->b, n->op);
                }
                paramWritten(l, l->reg);
                if (dst != l->reg) emit(OpMov, {dst, l->reg});
                return;
            }
            if (!l && n->op == Op::Add) {
                if (t->str == u"arguments" && !info_->arrow) fail("arguments");
                const uint32_t old = temp();
                emit(OpLoadFree, {old, node(t)});
                const uint32_t r = value(n->b);
                emit(OpAppendFree, {dst, node(t), old, r});
                return;
            }
            loadName(t, dst);
            if (logical) {
                const uint32_t skip = logicalSkip(n->op, dst);
                expr(n->b, dst);
                storeName(t, dst);
                patchHere(skip);
                return;
            }
            binWith(dst, dst, n->b, n->op);
            storeName(t, dst);
            return;
        }
        // A member: its object and key once, read, operate, write.
        const uint32_t o = value(t->a, false, {t->b, n->b});
        uint32_t k = kNone;
        if (t->flags & kComputed) {
            k = temp();
            expr(t->b, k);
            emit(OpGetElem, {dst, o, k});
        } else {
            emit(OpGetNamed, {dst, o, node(t)});
        }
        uint32_t skip = kNone;
        if (logical) {
            skip = logicalSkip(n->op, dst);
            expr(n->b, dst);
        } else {
            binWith(dst, dst, n->b, n->op);
        }
        if (k != kNone) emit(OpSetElem, {o, k, dst});
        else emit(OpSetNamed, {o, node(t), dst});
        if (skip != kNone) patchHere(skip);
    }
    // &&= ||= ??=: past the write when the current value decides.
    uint32_t logicalSkip(Op op, uint32_t cur) {
        if (op == Op::And) return jumpFwd(OpJumpIfFalse, {cur});
        if (op == Op::Or) return jumpFwd(OpJumpIfTrue, {cur});
        const uint32_t take = jumpFwd(OpJumpIfNullish, {cur});
        const uint32_t skip = jumpFwd(OpJump);
        patchHere(take);
        return skip;
    }

    void update(Node* n, uint32_t dst) {
        updateWhat(n, dst);
        argumentsWritten(n->a);
    }
    void updateWhat(Node* n, uint32_t dst) {
        Node* t = n->a;
        const bool prefix = (n->flags & kPrefix) != 0;
        const Opc step = n->op == Op::Inc ? OpInc : OpDec;
        TempMark m(*this);
        if (t->kind == N::Identifier) {
            const Local* l = findLocal(t->str);
            if (l && !l->is_const && l->slot < 0) {
                if (l->lexical) emit(OpCheckLex, {l->reg, node(t)});
                if (prefix) {
                    emit(step, {l->reg, l->reg});
                    if (dst != l->reg) emit(OpMov, {dst, l->reg});
                } else {
                    const uint32_t old = dst == l->reg ? temp() : dst;
                    emit(OpToNumeric, {old, l->reg});
                    emit(step, {l->reg, old});
                    if (old != dst) emit(OpMov, {dst, old});
                }
                paramWritten(l, l->reg);
                return;
            }
            const uint32_t cur = temp();
            loadName(t, cur);
            const uint32_t old = temp();
            emit(OpToNumeric, {old, cur});
            emit(step, {cur, old});
            storeName(t, cur);
            emit(OpMov, {dst, prefix ? cur : old});
            return;
        }
        if (t->kind != N::Member || t->a->kind == N::Super) fail("update target");
        const uint32_t o = value(t->a, false, {t->b});
        uint32_t k = kNone;
        const uint32_t cur = temp();
        if (t->flags & kComputed) {
            k = value(t->b);
            emit(OpGetElem, {cur, o, k});
        } else {
            emit(OpGetNamed, {cur, o, node(t)});
        }
        const uint32_t old = temp();
        emit(OpToNumeric, {old, cur});
        emit(step, {cur, old});
        if (k != kNone) emit(OpSetElem, {o, k, cur});
        else emit(OpSetNamed, {o, node(t), cur});
        emit(OpMov, {dst, prefix ? cur : old});
    }

    void unary(Node* n, uint32_t dst) {
        TempMark m(*this);
        switch (n->op) {
            case Op::TypeOf:
                if (n->a->kind == N::Identifier && !findLocal(n->a->str)) {
                    if (n->a->str == u"arguments" && !info_->arrow) fail("arguments");
                    emit(OpTypeofFree, {dst, node(n->a)});
                    return;
                }
                emit(OpTypeof, {dst, value(n->a)});
                return;
            case Op::Void: (void)value(n->a, true); emit(OpUndef, {dst}); return;
            case Op::Not: emit(OpNot, {dst, value(n->a)}); return;
            case Op::Neg: emit(OpNeg, {dst, value(n->a)}); return;
            case Op::Plus: emit(OpPlus, {dst, value(n->a)}); return;
            case Op::BitNot: emit(OpBitNot, {dst, value(n->a)}); return;
            case Op::Delete: {
                Node* t = n->a;
                if (t->kind == N::OptionalChain) fail("delete of a chain");
                if (t->kind == N::Member) {
                    if (t->a->kind == N::Super) fail("super");
                    const uint32_t o = value(t->a, false, {t->b});
                    if (t->flags & kOptional) fail("delete a?.b");
                    if (t->flags & kComputed) emit(OpDeleteElem, {dst, o, value(t->b)});
                    else emit(OpDeleteNamed, {dst, o, node(t)});
                    return;
                }
                if (t->kind == N::Identifier) {
                    if (findLocal(t->str)) emit(OpFalse, {dst});   // a declared variable: not deleted
                    else emit(OpDeleteFree, {dst, node(t)});
                    return;
                }
                (void)value(t, true);
                emit(OpTrue, {dst});
                return;
            }
            default: fail("unary operator");
        }
    }

    // Arguments with a ...list among them, gathered in an array of its own (a temporary).
    uint32_t spreadArray(const std::vector<Node*>& args) {
        const uint32_t arr = temp();
        emit(OpArrayNew, {arr});
        for (Node* k : args) {
            TempMark e(*this);
            if (k->kind == N::Spread) emit(OpArraySpread, {arr, value(k->a)});
            else emit(OpArrayPush, {arr, value(k)});
        }
        return arr;
    }
    // A call, or a tagged template: a call of its tag, with its texts and what's between them.
    void call(Node* n, uint32_t dst) {
        Node* callee = n->a;
        if (n->kind == N::Call && callee->kind == N::Super) {
            TempMark m(*this);
            if (hasSpread(n->kids)) {
                const uint32_t arr = spreadArray(n->kids);
                emit(OpSuperCall, {dst, 0, 0, arr});
            } else {
                const uint32_t start = next_;
                for (size_t i = 0; i < n->kids.size(); ++i) (void)temp();
                for (size_t i = 0; i < n->kids.size(); ++i) expr(n->kids[i], start + static_cast<uint32_t>(i));
                emit(OpSuperCall, {dst, start, static_cast<uint32_t>(n->kids.size()), kNone});
            }
            return;
        }
        TempMark m(*this);
        const uint32_t fn = temp();
        const uint32_t self = temp();
        Label* saved_short = short_;
        Label* chain = nullptr;
        // ((a?.b)(), too: called on a. With no a there's nothing to call: an error, that.)
        if (callee->kind == N::Member || (callee->kind == N::OptionalChain && callee->a->kind == N::Member)) {
            Node* mem = callee->kind == N::Member ? callee : callee->a;
            if (mem->a->kind == N::Super) {
                // super.m(...): found on the home object's prototype, called on this.
                emit(OpLoadThis, {self});
                TempMark k(*this);
                const uint32_t key = (mem->flags & kComputed) ? value(mem->b) : kNone;
                emit(OpSuperGet, {fn, node(mem), key});
            } else {
            if (callee->kind == N::OptionalChain) {
                chain = newLabel();
                short_ = chain;
            }
            expr(mem->a, self);
            if (mem->flags & kOptional) shortIfNullish(self);
            if (mem->flags & kComputed) {
                TempMark k(*this);
                emit(OpGetElem, {fn, self, value(mem->b)});
            } else {
                emit(OpGetNamed, {fn, self, node(mem)});
            }
            if (chain) {
                short_ = saved_short;
                const uint32_t got = jumpFwd(OpJump);
                place(chain);
                emit(OpUndef, {fn});
                emit(OpUndef, {self});
                patchHere(got);
            }
            }
        } else if (callee->kind == N::Identifier && !(callee->flags & kParenthesized) && !findLocal(callee->str)) {
            if (callee->str == u"arguments" && !info_->arrow) fail("arguments");
            emit(OpLoadCallee, {fn, self, node(callee)});
        } else {
            expr(callee, fn);
            emit(OpUndef, {self});
        }
        if (n->flags & kOptional) shortIfNullish(fn);
        if (hasSpread(n->kids)) {
            const uint32_t arr = spreadArray(n->kids);
            emit(OpCallArray, {dst, fn, self, arr, callSite(n)});
        } else if (n->kind == N::TaggedTemplate) {
            const std::vector<Node*>& parts = n->b->kids;   // (text, expression, text, …)
            const uint32_t start = next_, argc = 1 + static_cast<uint32_t>(parts.size() / 2);
            for (uint32_t i = 0; i < argc; ++i) (void)temp();
            emit(OpTagStrings, {start, node(n->b)});
            for (uint32_t i = 1; i < argc; ++i) expr(parts[i * 2 - 1], start + i);
            emit(OpCall, {dst, fn, self, start, argc, callSite(n)});
        } else {
            const uint32_t start = next_;
            for (size_t i = 0; i < n->kids.size(); ++i) (void)temp();
            for (size_t i = 0; i < n->kids.size(); ++i) expr(n->kids[i], start + static_cast<uint32_t>(i));
            emit(OpCall, {dst, fn, self, start, static_cast<uint32_t>(n->kids.size()), callSite(n)});
        }
    }

    void arrayLiteral(Node* n, uint32_t dst) {
        TempMark m(*this);
        bool simple = true;
        for (Node* k : n->kids)
            if (k->kind == N::Spread || k->kind == N::Hole) simple = false;
        if (simple && n->kids.size() <= 64) {
            const uint32_t start = next_;
            for (size_t i = 0; i < n->kids.size(); ++i) (void)temp();
            for (size_t i = 0; i < n->kids.size(); ++i) expr(n->kids[i], start + static_cast<uint32_t>(i));
            emit(OpNewArray, {dst, start, static_cast<uint32_t>(n->kids.size())});
            return;
        }
        const uint32_t a = temp();
        emit(OpArrayNew, {a});
        for (Node* k : n->kids) {
            TempMark e(*this);
            if (k->kind == N::Hole) emit(OpArrayHole, {a});
            else if (k->kind == N::Spread) emit(OpArraySpread, {a, value(k->a)});
            else emit(OpArrayPush, {a, value(k)});
        }
        emit(OpMov, {dst, a});
    }

    void objectLiteral(Node* n, uint32_t dst) {
        TempMark m(*this);
        const uint32_t o = temp();
        emit(OpNewObject, {o, static_cast<uint32_t>(n->kids.size())});
        for (Node* p : n->kids) {
            TempMark e(*this);
            if (p->flags & kSpreadProp) {
                emit(OpObjSpread, {o, value(p->b)});
                continue;
            }
            if (p->flags & (kGetter | kSetter | kMethodProp)) {
                uint32_t k = kNone;
                if (p->flags & kComputed) {
                    k = temp();
                    expr(p->a, k);
                }
                emit(OpDefineMethod, {o, node(p), k});
                continue;
            }
            if (p->flags & kComputed) {
                const uint32_t k = temp();
                expr(p->a, k);
                const uint32_t v = value(p->b);
                emit(OpDefineComputed, {o, k, v});
                continue;
            }
            if (p->str == u"__proto__" && !(p->flags & kShorthand)) {
                emit(OpSetProto, {o, value(p->b)});
                continue;
            }
            emit(OpDefineNamed, {o, node(p), value(p->b)});
        }
        emit(OpMov, {dst, o});
    }

    FunctionInfo* info_;
    std::shared_ptr<VmCode> code_;
    std::vector<Scope> scopes_;
    uint32_t next_ = 0, max_ = 0, floor_ = 0;
    int depth_ = 0;
    NodeNumbers node_index_;
    std::unordered_map<Node*, bool> assigns_;
    std::vector<Label*> labels_owned_;
    std::vector<std::unique_ptr<Label>> owned_;
    std::vector<std::unique_ptr<Finally>> owned_finallies_;
    std::vector<Finally*> finallies_;
    std::vector<Stub> stubs_;
    std::vector<Target> targets_;
    Label* short_ = nullptr;
    std::unordered_set<std::u16string_view> seen_inside_;   // (see `sees`)
    std::vector<std::u16string_view> bound_;   // (see `survey`)
    const Node* function_body_ = nullptr;      // of the function namesIn reads
    std::vector<int> scope_env_;   // each scope's block scope (block_envs), or -1
    uint32_t env_depth_ = 0;
    bool makes_functions_ = false;
    bool direct_eval_ = false;
    int survey_depth_ = 0;
};

bool vmOff() {
    static const bool off = std::getenv("XWEB_NO_VM") != nullptr;
    return off;
}
bool vmStats() {
    static const bool on = std::getenv("XWEB_VM_STATS") != nullptr;
    return on;
}

}  // namespace

void surveyNames(Program& prog) {
    if (vmOff() || !prog.root) return;
    try {
        FunctionInfo none;
        none.program = &prog;
        Compiler(&none).surveyAll(prog.root);
    } catch (const Unsupported&) {   // (nested too deeply: each says so when it's compiled)
    }
}

bool surveyFunction(Program& prog, FunctionInfo* fn) {
    if (vmOff()) return true;   // (nobody asks)
    try {
        FunctionInfo none;
        none.program = &prog;
        Compiler(&none).surveyOne(fn);
        return true;
    } catch (const Unsupported&) {
        return false;
    }
}

namespace {

// Once a function is compiled, its body goes: a page's functions that have run were most
// of what its scripts held (154 MB on naver.com). What its code still asks of the nodes is
// copied first: a name, a place in the source, the name of what's called; and whole, the
// functions and classes inside it (not their bodies, which have arenas of their own).
// Nothing inside it has run yet, as it's compiled before its own first call.
class KeepWhatRuns {
public:
    KeepWhatRuns(FunctionInfo* info, VmCode& code) : from_(info->own->places()), code_(code) {}
    void run() {
        size_t names = 0, nodes = 0;
        for (const Name* n : code_.nodes) {
            const Node* was = ofBody(n);
            if (was && was->kind == N::Template) nodes += 1 + (was->kids.size() + 1) / 2;
            else if (was && inFull(was)) nodes += count(was);
            else if (was) ++names;
        }
        counted_.clear();
        if (nodes) code_.kept = std::make_unique<NodeArena>(nodes);
        code_.names.reserve(names);   // (they stay put)
        for (Name*& n : code_.nodes) {
            const Node* was = ofBody(n);
            if (was && was->kind == N::Template) n = texts(was);
            else if (was && inFull(was)) n = whole(was);
            else if (was) copy(*was, *(n = &code_.names.emplace_back(was->kind)));
        }
    }

private:
    // (Null: a parameter's, which are with what's around the function.)
    const Node* ofBody(const Name* n) const {
        const Node* node = static_cast<const Node*>(n);
        // (Looked up, not looked through: youtube.com's main script is one function of
        // thousands of chunks, and asking each about each name took 0.2 s.)
        const auto after = std::upper_bound(from_.begin(), from_.end(), node,
                                            [](const Node* x, const auto& place) { return std::less<const Node*>()(x, place.first); });
        return after != from_.begin() && std::less<const Node*>()(node, std::prev(after)->second) ? node : nullptr;
    }
    // Those the code asks more of than a name (fullNode).
    static bool inFull(const Node* n) {
        return n->fn || n->kind == N::ClassExpr || n->kind == N::ClassDecl || n->kind == N::Regex;
    }
    // How many nodes whole() will make of it.
    size_t count(const Node* n) {
        if (!n || !counted_.insert(n).second) return 0;
        size_t many = 1 + count(n->a) + count(n->b) + count(n->c) + count(n->d);
        for (const Node* kid : n->kids) many += count(kid);
        if (const FunctionInfo* fn = n->fn; fn && counted_.insert(fn).second) {
            for (const Node* p : fn->params) many += count(p);
            for (const Node* f : fn->fields) many += count(f);
            if (!fn->own) many += count(fn->body);
        }
        return many;
    }
    static void copy(const Name& n, Name& k) {
        k.op = n.op;
        k.line = n.line;
        k.flags = n.flags;
        k.offset = n.offset;
        k.str = n.str;
        if (n.key) k.key = std::make_unique<PropertyKey>(*n.key);
        k.number = n.number;
        k.scope_hops = n.scope_hops;
        k.scope_slot = n.scope_slot;
    }
    // A template with its texts, every other one of its parts (OpTemplate).
    Node* texts(const Node* n) {
        Node* k = code_.kept->make(n->kind);
        copy(*n, *k);
        for (size_t i = 0; i < n->kids.size(); ++i) {
            k->kids.push_back(i % 2 == 0 ? code_.kept->make(n->kids[i]->kind) : nullptr);
            if (i % 2 == 0) copy(*n->kids[i], *k->kids[i]);
            if (i % 2 == 0 && (n->flags & kTagged)) k->kids[i]->str2 = n->kids[i]->str2;
        }
        return k;
    }
    Node* whole(const Node* n) {
        if (!n) return nullptr;
        if (const auto it = done_.find(n); it != done_.end()) return it->second;
        Node* k = done_[n] = code_.kept->make(n->kind);
        copy(*n, *k);
        k->str2 = n->str2;
        if (n->literal) k->literal = std::make_unique<JSString>(*n->literal);
        k->a = whole(n->a);
        k->b = whole(n->b);
        k->c = whole(n->c);
        k->d = whole(n->d);
        k->kids.reserve(n->kids.size());
        for (const Node* kid : n->kids) k->kids.push_back(whole(kid));
        if (n->lexical) {
            auto names = std::make_shared<const std::vector<std::u16string>>(*n->lexical);
            k->lexical = names.get();
            code_.kept->lexicals.push_back(std::move(names));
        }
        if (FunctionInfo* fn = k->fn = n->fn; fn && functions_.insert(fn).second) {
            for (Node*& p : fn->params) p = whole(p);
            for (Node*& f : fn->fields) f = whole(f);
            if (!fn->own && fn->body) fn->body = whole(fn->body);
        }
        return k;
    }
    const std::vector<std::pair<const Node*, const Node*>> from_;   // where the body's nodes are (NodeArena::places)
    VmCode& code_;
    std::unordered_map<const Node*, Node*> done_;
    std::unordered_set<const FunctionInfo*> functions_;
    std::unordered_set<const void*> counted_;
};

}  // namespace

VmCode* vmCodeForSlow(FunctionInfo* info) {
    if (info->vm_state == 1) return info->vm.get();
    ensureBody(info);
    if (info->vm_state == 2) return nullptr;
    info->vm_state = 2;
    if (vmOff()) return nullptr;
    Compiler c(info);
    try {
        info->vm = c.run();
        info->vm_state = 1;
        if (info->own) {
            KeepWhatRuns(info, *info->vm).run();
            info->body = nullptr;
            info->function_decls.clear();
            info->own.reset();
        }
        return info->vm.get();
    } catch (const Unsupported& u) {
        if (vmStats()) {
            std::string text = utf8(std::u16string_view(info->source).substr(0, 80));
            for (char& ch : text)
                if (ch == '\n') ch = ' ';
            std::fprintf(stderr, "[vm] not compiled (%s): %s\n", u.why, text.c_str());
        }
        return nullptr;
    }
}

void compileAhead(Program& prog) {
    // (youtube.com's main script is one function of 1.6 million words: 0.2 s of the page's
    // own thread. Those whose body wasn't let go are those called where they're written;
    // short ones take no time.)
    constexpr size_t kLong = 1000;
    std::vector<FunctionInfo*> soon;
    for (FunctionInfo& f : prog.functions)
        if (f.own && f.body && !f.lazy && f.source.size() >= kLong) soon.push_back(&f);
    // What's around a function first: once that's compiled, the nodes left of this one's
    // parameters are other ones (KeepWhatRuns).
    std::sort(soon.begin(), soon.end(), [](const FunctionInfo* a, const FunctionInfo* b) {
        return a->source.data() != b->source.data() ? std::less<const char16_t*>()(a->source.data(), b->source.data()) : a->source.size() > b->source.size();
    });
    for (FunctionInfo* f : soon) (void)vmCodeFor(f);
}

// ── Running ──

namespace {
// ToInt32 for a number this side of ±2^63 (not NaN or infinite): truncated, then its low
// 32 bits, as the tree-walker's binaryOp does; anything else goes the slow way.
inline bool int32Exact(double d) { return d > -9.2e18 && d < 9.2e18; }
// x % y as JavaScript has it (the sign of x, -0 kept): whole numbers the integer way.
inline double numberMod(double x, double y) {
    if (x >= 0 && y > 0 && x <= 2147483647.0 && y <= 2147483647.0) {
        const auto xi = static_cast<int32_t>(x), yi = static_cast<int32_t>(y);
        if (static_cast<double>(xi) == x && static_cast<double>(yi) == y) return xi == 0 ? x : static_cast<double>(xi % yi);   // (-0 is its own remainder)
    }
    return std::fmod(x, y);
}
inline int32_t toI32(double d) { return static_cast<int32_t>(static_cast<uint32_t>(static_cast<int64_t>(d))); }
// The JIT's: how hot a function gets before it's compiled (a call counts so many loop
// turns), and how many loop turns it runs before one goes by the interpreter's safe point.
constexpr uint32_t kJitHeat = 2000, kJitCallHeat = 20;
constexpr uint32_t kJitMisses = 64, kJitRecompiles = 4, kJitWrongs = 4;   // (jitMissed)
constexpr uint32_t kInlineNotes = 16384, kInlineRecompiles = 4;   // (VmCode::inline_notes)
constexpr int32_t kJitFuel = 1000;
// Compiling takes as long as the function is, so a big one is to earn it: a loop turn
// each so many words before it's compiled, a call each so many before it's compiled again
// with what it calls in it. (youtube.com's player is one function of 307,000 words that
// runs once: it was compiled five times, 0.16 s, for its first loops and helpers.)
constexpr size_t kWordsATurn = 2, kWordsACall = 16;
constexpr uint32_t kPureRegs = 16;   // (VmCode::pure)

bool vmProfiling();

const jit::Helpers& jitHelpers();

}  // namespace

// Object's own fields, for the machine code (a friend of it).
JSString::Places JSString::places() noexcept {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
    static_assert(offsetof(Rep, refs) == 0);
    return {offsetof(Rep, s), offsetof(Rep, base), offsetof(Rep, off), offsetof(Rep, len)};
#pragma clang diagnostic pop
}
struct ObjectLayout {
    static void fill(jit::Layout& x) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
        x.obj_shape = offsetof(Object, shape_);
        x.obj_values = offsetof(Object, values_);
        x.obj_later = offsetof(Object, later_);
        x.obj_proto = offsetof(Object, prototype);
        x.obj_html_dda = offsetof(Object, html_dda);
        x.obj_cursor = offsetof(Object, cursor);
        x.obj_target = offsetof(Object, target);
        x.obj_iter_kind = offsetof(Object, iter_kind);
#pragma clang diagnostic pop
    }
};

namespace {

void directLayout(jit::DirectLayout& x);   // (below, with the context)

// Where machine code finds an array's elements and a variable's value.
void textLayout(jit::Layout& x) {
    const JSString::Places at = JSString::places();
    x.text = at.text;
    x.text_base = at.base;
    x.text_off = at.off;
    x.text_len = at.len;
    // (A u16string as the machine code reads it: short, twice its length in the first byte
    // and the characters from the third; long, the first bit set, then its length, then
    // where they are.)
    const std::u16string near = u"abc", far(40, u'x');
    static_assert(sizeof near == 24);
    unsigned char s[24];
    uint64_t l[3];
    std::memcpy(s, static_cast<const void*>(&near), sizeof s);
    std::memcpy(l, static_cast<const void*>(&far), sizeof l);
    x.strings = x.known && !std::getenv("XWEB_JIT_NO_STRINGS") && s[0] == 6 && static_cast<const void*>(near.data()) == reinterpret_cast<const char*>(&near) + 2 &&
                (l[0] & 1) == 1 && l[1] == 40 && l[2] == reinterpret_cast<uint64_t>(far.data());
}
const jit::Layout& jitLayout() {
    static const jit::Layout l = [] {
        jit::Layout x;
        if (std::getenv("XWEB_JIT_CALLS")) return x;   // (none: each by a call out, to compare)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
        x.cls = offsetof(Object, cls);
        x.extensible = offsetof(Object, extensible);
        x.elements = offsetof(Object, elements);
        x.value = offsetof(Binding, value);
        x.initialized = offsetof(Binding, initialized);
        x.fn_code = offsetof(Object, code);
        x.code_info = offsetof(FunctionData, info);
        x.code_closure = offsetof(FunctionData, closure);
        x.cache_shape = offsetof(VmCode::PropCache, shape);
        x.cache_up1 = offsetof(VmCode::PropCache, up1);
        x.cache_up2 = offsetof(VmCode::PropCache, up2);
        x.cache_depth = offsetof(VmCode::PropCache, depth);
        x.cache_slot = offsetof(VmCode::PropCache, slot);
        x.cache_size = sizeof(VmCode::PropCache);
#pragma clang diagnostic pop
        ObjectLayout::fill(x);
        x.array = static_cast<uint8_t>(ObjectClass::Array);
        // (A vector begins with where its elements are, then where they end.)
        std::vector<Value> probe(3);
        probe.reserve(8);
        const Value* ends[2];
        static_assert(sizeof probe >= sizeof ends && sizeof(Value) == 8 && sizeof(bool) == 1 && sizeof(ObjectClass) == 1);
        std::memcpy(ends, static_cast<const void*>(&probe), sizeof ends);
        x.known = ends[0] == probe.data() && ends[1] == probe.data() + 3;
        // (A shared_ptr begins with what it points to.)
        const auto data = std::make_shared<FunctionData>();
        const void* first;
        static_assert(sizeof data >= sizeof first);
        std::memcpy(&first, static_cast<const void*>(&data), sizeof first);
        x.calls = x.known && first == data.get() && !std::getenv("XWEB_JIT_NO_INLINE");
        static_assert(sizeof(Property) == 32 && sizeof(VmCode::PropCache::depth) == 4 && sizeof(VmCode::PropCache::slot) == 4);
        x.props = x.known && !std::getenv("XWEB_JIT_NO_PROPS");
        textLayout(x);
        if (x.calls && !std::getenv("XWEB_JIT_NO_DIRECT")) directLayout(x.direct);
        return x;
    }();
    return l;
}

// A function's property caches for its machine code, and what their names say.
jit::Caches jitCaches(const VmCode& code) {
    jit::Caches c{code.get_cache.data(), code.get_cache.size()};
    c.set = code.set_cache.data();
    c.sets = code.set_cache.size();
    c.set_first = code.set_nodes.first;
    c.tries = !code.handlers.empty();
    c.lengths.resize(code.get_cache.size());
    uint32_t reg = kNone;   // the last register a charCodeAt was read into
    for (const uint32_t pc : code.starts) {
        const uint32_t* o = code.ops.data() + pc;
        if (o[0] == OpGetNamed) {
            const std::u16string& name = code.nodes[o[3]]->str;
            if (o[3] < c.lengths.size()) c.lengths[o[3]] = name == u"length";
            if (name == u"charCodeAt") reg = o[1];
        } else if (o[0] == OpCall && o[2] == reg) {
            c.char_code_at.push_back(pc);
        }
    }
    return c;
}

// Warmer by so much; compiled to machine code once hot enough (the code, if any).
const jit::Code* compileJit(VmCode& code) {
    if (!jit::enabled() || vmProfiling()) return nullptr;
    std::vector<uint64_t> bits(code.consts.size());
    static_assert(sizeof(Value) == sizeof(uint64_t));
    if (!bits.empty()) std::memcpy(bits.data(), static_cast<const void*>(code.consts.data()), bits.size() * sizeof(uint64_t));
    if (code.places.empty()) code.places.resize(code.free_nodes.first + code.free_nodes.count);
    if (code.jit) code.jit_retired.push_back(std::move(code.jit));
    // Calls of small functions that work on their registers alone, done in place.
    std::vector<jit::Inline> inlines;
    std::vector<jit::Direct> directs;
    for (const auto& [pc, info] : code.calls_seen) {
        VmCode* cc = info ? vmCodeFor(info) : nullptr;
        if (!cc || cc == &code || !cc->light || !cc->jit) continue;
        const bool make = code.ops[pc] == OpNew;
        if (make && (info->derived || !info->fields.empty())) continue;
        if (jitLayout().direct.known && code.prog && cc->nregs <= jit::kDirectRegs) {
            if (std::find(code.inline_tried.begin(), code.inline_tried.end(), pc) == code.inline_tried.end()) code.inline_tried.push_back(pc);
            const Name* at = code.nodes[code.ops[pc + (make ? 5 : 6)]];
            jit::Direct& d = directs.emplace_back();
            d.pc = pc;
            d.info = info;
            d.code = cc;
            d.nregs = cc->nregs;
            d.nparams = cc->nparams;
            d.arrow = info->arrow;
            d.strict = info->strict;
            d.url = &code.prog->url;
            d.lines = &code.prog->line_starts;
            const uint32_t place[] = {static_cast<uint32_t>(at->line), static_cast<uint32_t>(at->offset)};
            std::memcpy(&d.line_offset, place, sizeof place);
            d.name = &info->name;
        }
        if (make || cc->ops.size() > jit::kInlineWords || cc->nregs > jit::kInlineRegs) continue;
        if (std::find(code.inline_tried.begin(), code.inline_tried.end(), pc) == code.inline_tried.end()) code.inline_tried.push_back(pc);
        jit::Inline& in = inlines.emplace_back();
        in.pc = pc;
        in.info = info;
        in.ops = &cc->ops;
        in.starts = &cc->starts;
        in.consts.resize(cc->consts.size());
        if (!in.consts.empty()) std::memcpy(in.consts.data(), static_cast<const void*>(cc->consts.data()), in.consts.size() * sizeof(uint64_t));
        in.nregs = cc->nregs;
        in.nparams = cc->nparams;
        if (cc->places.empty()) cc->places.resize(cc->free_nodes.first + cc->free_nodes.count);
        if (cc->get_cache.size() < cc->gets) cc->get_cache.resize(cc->gets);   // (never again: they stay put)
        if (cc->set_cache.size() < cc->set_nodes.count) cc->set_cache.resize(cc->set_nodes.count);
        in.places = cc->places.data();
        in.caches = jitCaches(*cc);
        in.arrow = info->arrow;
    }
    if (code.get_cache.size() < code.gets) code.get_cache.resize(code.gets);
    if (code.set_cache.size() < code.set_nodes.count) code.set_cache.resize(code.set_nodes.count);
    jit::Caches caches = jitCaches(code);
    caches.direct = std::move(directs);
    caches.nregs = code.nregs;
    caches.nparams = code.nparams;
    caches.wrong = &code.jit_wrong;
    caches.guessed_wrong = code.jit_guessed_wrong;
    code.jit = jit::compile(code.ops, code.starts, bits, jitHelpers(), jitLayout(), code.places.data(), code.jit_avoid, inlines, caches);
    code.inline_notes = jitLayout().calls ? kInlineNotes : 0;
    code.light = code.jit && code.jit->whole() && !code.needs_env && code.nregs <= kStackRegs;
    code.pure = code.light && code.jit->pure() && code.nregs <= kPureRegs;
    code.direct_fn = code.light ? code.jit->start() : nullptr;
    code.direct_at = code.light ? code.jit->first() : nullptr;
    // XWEB_JIT_WHY=1: each function compiled, whether its calls are machine code alone
    // (light) and the instructions that aren't (by number and place: vm_ops.h).
    if (static const bool why = std::getenv("XWEB_JIT_WHY") != nullptr; why) {
        std::fprintf(stderr, "[why] ops=%zu light=%d whole=%d env=%d nregs=%u not:", code.ops.size(), code.light, code.jit ? code.jit->whole() : -1, code.needs_env, code.nregs);
        if (code.jit) for (const uint32_t pc : code.starts) if (!code.jit->fast(pc)) std::fprintf(stderr, " %u@%u", code.ops[pc], pc);
        std::fprintf(stderr, "\n");
    }
    return code.jit.get();
}

// The function an OpCall called (VmCode::calls_seen).
// One that calls another is taken to go on with that one, twice at most: a helper that puts
// a better one in its own place at its first call (Babel's typeof) is another from then on.
void noteCall(VmCode& code, uint32_t pc, FunctionInfo* info) {
    const auto [it, added] = code.calls_seen.try_emplace(pc, info);
    if (added || it->second == info || !it->second) return;
    const bool often = std::count(code.calls_changed.begin(), code.calls_changed.end(), pc) >= 2;
    it->second = often ? nullptr : info;
    if (often) return;
    code.calls_changed.push_back(pc);
    std::erase(code.inline_tried, pc);
}

const jit::Code* compileJit(VmCode& code);

// A call of compiled `callee` (function f) at pc, from compiled code or the interpreter
// (VmCode::inline_notes): noted, and once the caller's compiled, compiled again if it's
// one to be done in place that it wasn't compiled with. (The code running now is kept: it
// goes on, and its loop comes into the new.)
[[gnu::noinline]] void considerInline(VmCode& code, uint32_t pc, Object* f, const VmCode& callee, const Program* caller) {
    if (code.jit_tried) --code.inline_notes;
    if (f->code->program.get() != caller || &callee == &code) return;
    code.prog = caller;
    noteCall(code, pc, f->code->info);
    if (!code.jit_tried) return;
    if (!callee.light || !callee.jit || code.inline_recompiles >= kInlineRecompiles) return;
    if (kInlineNotes - code.inline_notes < code.ops.size() / kWordsACall && !jit::eager()) return;   // (not called enough yet, for its size)
    if ((code.ops[pc] == OpNew || callee.ops.size() > jit::kInlineWords || callee.nregs > jit::kInlineRegs) && !(jitLayout().direct.known && callee.nregs <= jit::kDirectRegs)) return;
    const auto it = code.calls_seen.find(pc);
    if (it == code.calls_seen.end() || !it->second) return;
    if (std::find(code.inline_tried.begin(), code.inline_tried.end(), pc) != code.inline_tried.end()) return;
    ++code.inline_recompiles;
    compileJit(code);
}

[[gnu::noinline]] const jit::Code* warm(VmCode& code, uint32_t by) {
    if (code.jit_tried) return nullptr;
    if ((code.heat += by) < std::max<size_t>(kJitHeat, code.ops.size() / kWordsATurn) && !jit::eager()) return nullptr;
    code.jit_tried = true;
    return compileJit(code);
}

// s.charCodeAt(i), String.prototype's own, on a string with a number: the code unit (or NaN)
// worked out here, not through a call to the built-in (BBC's styled-components hashes all
// its CSS a character at a time, and the calls kept the page from drawing for seconds).
// o: an OpCall's operands. False: not that, called as usual.
static bool charCodeAtFast(Runtime& rt, const Object* f, Value* r, const uint32_t* o) noexcept;

// s[i], a string and an index in it: its code unit as a string (those below 256 made once).
// False: anything else, for the usual way.
static bool stringElemFast(Runtime& rt, const Value& base, const Value& k, Value& out) {
    if (!base.isString() || !k.isNumber()) return false;
    const double d = k.asNumber();
    const std::u16string_view s = base.stringView();
    if (!(d >= 0 && d < static_cast<double>(s.size()))) return false;
    const auto i = static_cast<size_t>(d);
    if (static_cast<double>(i) != d) return false;
    const char16_t c = s[i];
    if (c < 256) {
        Value& one = rt.one_char_strings[c];
        if (one.isUndefined()) one = Value::string(std::u16string(1, c));
        out = one;
    } else {
        out = Value::string(std::u16string(1, c));
    }
    return true;
}

// a[d] = v at an array's end, or in a hole: as Runtime::set puts it there (which asks for
// the key as a string first). A page's hash filled its arrays so, `words[i >>> 2] |= x`,
// one write in four at the end. False: not that case, or no memory; nothing done.
static bool elementAdded(Object* a, double d, const Value& v) noexcept {
    if (a->cls != ObjectClass::Array || !a->extensible || a->length_readonly || !a->shape() || a->shapedCount() != 0) return false;
    if (!(d >= 0 && d <= static_cast<double>(a->elements.size()))) return false;
    const auto i = static_cast<size_t>(d);
    if (static_cast<double>(i) != d || i > 100'000'000) return false;
    if (i < a->elements.size()) {
        if (!a->elements[i].isEmpty()) return false;
        a->elements[i] = v;
        return true;
    }
    try {
        a->elements.push_back(v);
    } catch (...) {
        return false;
    }
    return true;
}

static bool charCodeAtFast(Runtime& rt, const Object* f, Value* r, const uint32_t* o) noexcept {
    if (f != rt.string_char_code_at || !f || o[5] < 1) return false;
    const Value& t = r[o[3]];
    const Value& a = r[o[4]];
    if (!t.isString() || !a.isNumber()) return false;
    const double d = a.asNumber();
    const double i = d != d ? 0 : std::trunc(d);   // (as toIntegerOrInfinity)
    const std::u16string_view s = t.stringView();
    const double v = i >= 0 && i < static_cast<double>(s.size()) ? static_cast<double>(s[static_cast<size_t>(i)]) : std::nan("");
    r[o[1]] = Value::number(v);
    return true;
}

// The machine code stopped at pc, a fast path's guard saying no: once that's happened
// often there, compiled again without it (the code to go on in).
[[gnu::noinline]] const jit::Code* jitMissed(VmCode& code, uint32_t pc, Opc op) {
    if (const uint32_t wrong = std::exchange(code.jit_wrong, 0)) {
        if (++code.jit_wrongs < kJitWrongs) return code.jit.get();
        code.jit_wrongs = 0;
        code.jit_guessed_wrong.push_back(wrong - 1);
        return compileJit(code);
    }
    if (op == OpSite || op == OpLoop || op == OpEndFinally) return code.jit.get();   // (by design, now and then)
    if (++code.jit_misses[pc] < kJitMisses || code.jit_retired.size() >= kJitRecompiles + code.jit_guessed_wrong.size()) return code.jit.get();
    code.jit_avoid.push_back(pc);
    code.jit_misses.clear();
    return compileJit(code);
}

bool vmProfiling() {
    static const bool on = std::getenv("XWEB_JS_PROFILE") != nullptr;
    return on;
}
}  // namespace

// Whether a call can be machine code alone (runLight).
bool Interpreter::light(const VmCode& code, const FunctionInfo* info, const Object* new_target) {
    return code.light && (!new_target || (!info->derived && info->fields.empty()));
}

// A call from compiled code to compiled code, without Runtime::call's way round: no
// dispatch on the kind of function, no roots to register (the arguments are the
// caller's registers, on the stack), its frame on the call stack all the same.
Value Interpreter::callCompiled(Object* f, VmCode& code, const Value& this_value, const std::span<const Value>& args, Object* new_target) {
    if (rt_.call_depth >= Runtime::kMaxCallDepth) rt_.throwError("RangeError", "too much recursion");
    ++rt_.call_depth;
    struct Down {
        size_t& d;
        ~Down() { --d; }
    } down{rt_.call_depth};
    Interpreter callee(rt_, f->code->program);
    FunctionInfo* info = f->code->info;
    callee.owns_scopes_ = ownsScopes(info);
    callee.owned_base_ = rt_.owned_stack.size();
    struct Frame {
        size_t depth;
        explicit Frame(const std::u16string* name) : depth(callFrames().size()) {
            if (depth < 4096) callFrames().push_back({throwSite(), name});
        }
        ~Frame() {
            if (callFrames().size() > depth) callFrames().resize(depth);
        }
    } frame(&info->name);
    rt_.safePoint();
    if (light(code, info, new_target)) return callee.runLight(f, code, this_value, args, new_target);
    return callee.runVm(f, code, this_value, args, new_target);
}

namespace {

// XWEB_LOOKUP_STATS=1: where named gets and sets leave their caches for slower ways, and
// why, counted by the reason, the object's class and the key; the most common on stderr
// now and then ("[lookups] ..."). Only on those ways: a cache's hit counts nothing.
[[gnu::cold, gnu::noinline]] void noteLookupSlow(const char* why, const Value* v, const Object* o, const PropertyKey* key) {
    static std::mutex mu;
    static auto* counts = new std::unordered_map<std::string, uint64_t>;
    static uint64_t total = 0;
    static const char* const kClasses[] = {"Ordinary", "Array", "Function", "Error", "Boolean", "Number", "String", "Symbol", "Arguments", "Map",
                                           "Set", "Iterator", "RegExp", "Promise", "Generator", "AsyncGenerator", "Internal", "WeakMap", "WeakSet",
                                           "WeakRef", "Date", "ArrayBuffer", "TypedArray", "DataView", "Proxy", "BigInt"};
    std::string k = why;
    k += " | ";
    if (o) {
        const auto c = static_cast<size_t>(o->cls);
        k += c < std::size(kClasses) ? kClasses[c] : "?";
        if (!o->shape()) k += " (no shape)";
        if (o->ownLater()) k += " (own later)";
        int depth = 0;
        std::string why_up;
        for (const Object* u = o->prototype; u && depth < 8; u = u->prototype) {
            ++depth;
            if (why_up.empty() && !u->shape()) {
                // (Which one: by the name of its constructor, where it has one of its own.)
                std::string named;
                thread_local const PropertyKey k_ctor(u"constructor"), k_name(u"name");
                if (const Property* c = u->own(k_ctor); c && !(c->flags & kAccessor) && c->value.isObject())
                    if (const Property* n = c->value.asObject()->own(k_name); n && n->value.isString()) named = utf8(n->value.asString());
                why_up = " (no shape at " + std::to_string(depth) + (named.empty() ? "" : " " + named) + ")";
            }
        }
        k += " up " + std::to_string(depth) + why_up;
    } else if (v) {
        k += v->isString() ? "a string" : v->isNumber() ? "a number" : v->isBoolean() ? "a boolean" : v->isNullish() ? "null or undefined" : "a primitive";
    } else {
        k += "-";
    }
    if (key) k += " | " + (key->isSymbol() ? std::string("[a symbol]") : utf8(key->name));
    std::lock_guard<std::mutex> lock(mu);
    ++(*counts)[k];
    if (++total % 100000 != 0) return;
    std::vector<std::pair<uint64_t, const std::string*>> top;
    for (const auto& [name, n] : *counts) top.push_back({n, &name});
    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::fprintf(stderr, "[lookups] after %llu slow ways (%zu kinds):\n", static_cast<unsigned long long>(total), counts->size());
    for (size_t i = 0; i < top.size() && i < 40; ++i) std::fprintf(stderr, "[lookups] %8llu %s\n", static_cast<unsigned long long>(top[i].first), top[i].second->c_str());
}
inline void noteLookup(const char* why, const Object* o, const PropertyKey* key, const Value* v = nullptr) {
    static const bool on = std::getenv("XWEB_LOOKUP_STATS") != nullptr;
    if (on) [[unlikely]] noteLookupSlow(why, v, o, key);
}

// A key the shapes alone answer for on any object but a proxy: not an index, not "length",
// nothing a typed array would read as a number.
bool shapeKey(const PropertyKey& k) {
    if (k.isSymbol()) return true;
    const std::u16string& n = k.name;
    if (n.empty() || n == u"length" || n == u"Infinity" || n == u"NaN") return false;
    const char16_t c = n[0];
    return !(c >= u'0' && c <= u'9') && c != u'-';
}

// o's key by a place's other finds: the property, or null with `absent` set when it's
// nowhere on o's chain; null and not `absent` when none of them is o's.
inline const Property* moreGet(const VmCode::MoreGets& m, Object* o, bool& absent) {
    for (const VmCode::MoreGets::Way& w : m.ways) {
        if (!w.n || o->shape() != w.chain[0]) continue;
        Object* h = o;
        uint32_t i = 0;
        for (;;) {
            if (!h || h->shape() != w.chain[i] || (w.lazy && h->ownLater())) break;
            if (i + 1 == w.n) {
                if (w.absent) {
                    if (h->prototype) break;   // (a longer chain than the one seen)
                    absent = true;
                    return nullptr;
                }
                return &h->slot(w.slot);
            }
            h = h->prototype;
            ++i;
        }
    }
    return nullptr;
}

// Where key is from o up, or that it's nowhere, by shapes. False where shapes can't say
// (an object without one on the way, too far up, a private name that isn't there: an
// error).
bool findWay(Object* o, const PropertyKey& key, VmCode::MoreGets::Way& w) {
    const size_t h = Object::keyHash(key);
    w.lazy = Object::isFunctionsOwn(key);
    Object* cur = o;
    for (; cur && w.n < VmCode::MoreGets::kDepth; cur = cur->prototype) {
        if (!cur->shape() || (w.lazy && cur->ownLater())) return false;
        w.chain[w.n++] = cur->shape();
        if (const ptrdiff_t at = cur->shape()->find(key, h); at >= 0) {
            if (const Property& p = cur->slot(static_cast<size_t>(at)); (p.flags & kAccessor) && !p.getter && isPrivateKey(key)) return false;
            w.slot = static_cast<uint32_t>(at);
            return true;
        }
    }
    if (cur || isPrivateKey(key)) return false;
    w.absent = true;
    return true;
}

// A named get at node `at` of code, by its caches, filling them when they don't know o:
// the property; or null with `absent` set (undefined); or null (the slow way's to find).
const Property* lookupCached(VmCode& code, uint32_t at, Object* o, const PropertyKey& key, bool& absent);

// The property a cache says o's key is, if it still is.
inline Property* cachedGet(const VmCode::PropCache& c, Object* o) {
    if (o->shape() != c.shape || !c.shape || (c.lazy && o->ownLater())) return nullptr;
    Object* h = o;
    if (c.depth >= 1) {
        h = h->prototype;
        if (!h || h->shape() != c.up1 || (c.lazy && h->ownLater())) return nullptr;
        if (c.depth == 2) {
            h = h->prototype;
            if (!h || h->shape() != c.up2 || (c.lazy && h->ownLater())) return nullptr;
        }
    }
    return &h->slot(c.slot);
}

// The first cache's find as one of the others.
VmCode::MoreGets::Way wayOf(const VmCode::PropCache& c) {
    VmCode::MoreGets::Way w;
    const Shape* shapes[3] = {c.shape, c.up1, c.up2};
    for (uint32_t d = 0; d <= c.depth && d < 3; ++d) w.chain[w.n++] = shapes[d];
    w.slot = c.slot;
    w.lazy = c.lazy;
    return w;
}

VmCode::MoreGets& moreOf(VmCode& code, uint32_t at) {
    if (code.more_gets.size() < code.gets) code.more_gets.resize(code.gets);
    auto& m = code.more_gets[at];
    if (!m) m = std::make_unique<VmCode::MoreGets>();
    return *m;
}

const Property* lookupCached(VmCode& code, uint32_t at, Object* o, const PropertyKey& key, bool& absent) {
    if (code.get_cache.size() < code.gets) code.get_cache.resize(code.gets);
    VmCode::PropCache& c = code.get_cache[at];
    if (const Property* p = cachedGet(c, o)) return p;
    if (!shapeKey(key)) {
        noteLookup("get: not a key for shapes", o, &key);
        return nullptr;
    }
    VmCode::MoreGets* more = at < code.more_gets.size() ? code.more_gets[at].get() : nullptr;
    if (more) {
        if (const Property* p = moreGet(*more, o, absent); p || absent) {
            noteLookup("get: by the other caches", nullptr, nullptr);
            return p;
        }
        if (more->givenUp() && (more->tries++ & 255)) {
            noteLookup("get: place given up", o, &key);
            return nullptr;
        }
    }
    VmCode::MoreGets::Way w;
    if (!findWay(o, key, w)) {
        noteLookup("get: shapes can't say", o, &key);
        VmCode::MoreGets& m = moreOf(code, at);
        ++m.tries;
        ++m.fails;
        return nullptr;
    }
    if (more) ++more->tries;
    noteLookup(more ? "get: new way at a place with others" : "get: new way", o, &key);
    // New here. The first cache (the machine code's own) has the newest find when it can
    // hold it (as close as two prototypes up); what it had goes in the others.
    if (!w.absent && w.n <= 3) {
        const VmCode::PropCache was = c;
        c.shape = w.chain[0];
        c.up1 = w.n > 1 ? w.chain[1] : nullptr;
        c.up2 = w.n > 2 ? w.chain[2] : nullptr;
        c.depth = w.n - 1;
        c.slot = w.slot;
        c.lazy = w.lazy;
        if (was.shape) {
            VmCode::MoreGets& m = moreOf(code, at);
            m.ways[m.next++ % VmCode::MoreGets::kWays] = wayOf(was);
        }
        return cachedGet(c, o);
    }
    VmCode::MoreGets& m = moreOf(code, at);
    m.ways[m.next++ % VmCode::MoreGets::kWays] = w;
    return moreGet(m, o, absent);
}

// A set that would add the key to o as a cache saw it before: o and its chain the same
// shapes (so nothing on the chain has the key: no setter, nothing read-only).
inline bool cachedAdd(const VmCode::PropCache& c, Object* o) {
    if (!c.added || o->shape() != c.added->parent() || !o->extensible || o->ownLater()) return false;
    // (The chain's shapes, then null where it ends: each one there has a shape.)
    Object* p = o->prototype;
    for (int i = 0; i < 3; ++i, p = p->prototype) {
        if (!p) return c.chain[i] == nullptr;
        if (!p->shape() || p->shape() != c.chain[i] || p->ownLater()) return false;
    }
    return p == nullptr;
}

// A set by one of a place's caches: o's own writable property where the cache says, or the
// key added as the cache saw it be. False: not one this cache knows (nothing done).
inline bool cachedSet(const VmCode::PropCache& c, Object* o, const Value& v) {
    if (c.shape && o->shape() == c.shape && !o->ownLater()) {
        Property& p = o->slot(c.slot);
        if ((p.flags & (kAccessor | kWritable)) == kWritable) {
            p.value = v;
            return true;
        }
    }
    if (cachedAdd(c, o)) {
        o->addShaped(const_cast<Shape*>(c.added), Property{v});
        return true;
    }
    return false;
}
// By the place's other caches (past set_cache's own).
inline bool moreSet(const VmCode& code, uint32_t at, Object* o, const Value& v) {
    if (at >= code.more_sets.size() || !code.more_sets[at]) return false;
    for (const VmCode::PropCache& w : code.more_sets[at]->ways)
        if (cachedSet(w, o, v)) return true;
    return false;
}
// What obj->shape() is now that `key` was set there, `before` it: the place it's at, or the
// key added and the chain it was added over. False: nothing to go by next time.
bool setFind(Object* obj, const Shape* before, const PropertyKey& key, VmCode::PropCache& c) {
    if (!obj->shape() || !before || obj->ownLater()) return false;
    const ptrdiff_t at = obj->shape()->find(key, Object::keyHash(key));
    if (at < 0) return false;
    if (before == obj->shape()) {
        c.shape = before;
        c.slot = static_cast<uint32_t>(at);
        return true;
    }
    if (obj->shape()->parent() != before || static_cast<size_t>(at) + 1 != obj->shape()->count() || obj->slot(static_cast<size_t>(at)).flags != kDefaultFlags) return false;
    Object* p = obj->prototype;
    for (int i = 0; i < 3 && p; ++i, p = p->prototype) {
        if (!p->shape() || p->ownLater()) return false;
        c.chain[i] = p->shape();
    }
    if (p) return false;
    c.added = obj->shape();
    return true;
}
// A new find for the set at `at` (set_nodes.of): into set_cache (what the machine code checks first), what
// was there going among the others.
void rememberSet(VmCode& code, uint32_t at, const VmCode::PropCache& found) {
    if (code.set_cache.size() < code.set_nodes.count) code.set_cache.resize(code.set_nodes.count);
    VmCode::PropCache& c = code.set_cache[at];
    if ((found.shape && found.shape == c.shape && found.slot == c.slot) || (found.added && found.added == c.added)) return;   // (known)
    if (c.shape || c.added) {
        if (code.more_sets.size() < code.set_nodes.count) code.more_sets.resize(code.set_nodes.count);
        auto& m = code.more_sets[at];
        if (!m) m = std::make_unique<VmCode::MoreSets>();
        m->ways[m->next++ % VmCode::MoreSets::kWays] = c;
    }
    c = found;
}

}  // namespace

// What the JIT's calls out work with: a running function's (runVm's).
struct JitCtx {
    Interpreter* in = nullptr;
    Runtime* rt = nullptr;
    VmCode* code = nullptr;
    Env* closure = nullptr;
    Object* global = nullptr;
    bool plain_global = false;
    Value* r = nullptr;
    // `this`, if it's known (not a derived constructor's, nor one to be boxed yet); an
    // arrow's is its closure's.
    bool this_known = false, arrow = false;
    bool thrown = false;   // a call from the machine code threw: t_thrown has it
    Value this_value;
    std::span<const Value> args;   // the call's arguments (OpArgLen, OpArgElem)
    // What a call from here to more machine code shares with it (JitHelpers::lightCall).
    jit::Frame* frame = nullptr;
    ThrowSite* site = nullptr;
    std::vector<CallFrame>* calls = nullptr;
    const char* floor = nullptr;   // how far down this stack a direct call may go (null: any)
    Value global_value;            // the global object, a sloppy function's `this`
    void share(jit::Frame& f) {
        frame = &f;
        site = &throwSite();
        calls = &callFrames();
        floor = stackFloor(*rt, static_cast<const char*>(__builtin_frame_address(0)));
        global_value = Value::object(global);
    }
    [[gnu::always_inline]] void setThis(const FunctionInfo* info, const Value& v) {
        arrow = info->arrow;
        if (arrow) return;
        this_known = info->strict || v.isObject() || v.isNullish() || v.isEmpty();
        if (this_known) this_value = info->strict || v.isObject() ? v : Value::object(rt->global());
    }
};

namespace {
// What a call from machine code threw, on its way through it (which nothing can be thrown
// through): put here by the helper, thrown again by whoever ran the machine code. Nothing
// runs in between.
thread_local std::exception_ptr t_thrown;
[[noreturn, gnu::noinline]] void throwAgain() {
    const std::exception_ptr e = std::exchange(t_thrown, nullptr);
    std::rethrow_exception(e);
}

Object* newThisOf(Runtime& rt, const VmCode& code, const Value& proto) {
    Object* obj = rt.newObject(proto.isObject() ? proto.asObject() : rt.object_prototype);
    if (code.ctor_props) obj->reserveProps(code.ctor_props);
    return obj;
}
// A constructor's new object, from new.target's prototype.
Object* newThis(Runtime& rt, VmCode& code, Object* new_target) {
    thread_local const PropertyKey key{u"prototype"};
    const Property* own = new_target->ownLater() ? nullptr : new_target->own(key);
    return newThisOf(rt, code, own && !(own->flags & kAccessor) ? own->value : rt.get(Value::object(new_target), key));
}
}  // namespace

// A call of a function that only works on its registers (VmCode::pure: minified code's
// rotates and clamps, called by the million): its machine code, with none of a call's
// trappings. False: it stopped on the way, having changed nothing, to be called properly.
[[gnu::always_inline]] inline bool callPure(Runtime& rt, VmCode& code, const std::span<const Value>& args, Value& out) {
    const uint32_t n = code.nregs;
    alignas(Value) unsigned char room[sizeof(Value) * kPureRegs];
    Value* const r = reinterpret_cast<Value*>(room);
    const size_t na = std::min<size_t>(args.size(), code.nparams);
    for (size_t i = 0; i < na; ++i) new (&r[i]) Value(args[i]);
    for (size_t i = na; i < n; ++i) new (&r[i]) Value();
    jit::Frame f;
    f.r = r;
    f.steps = rt.stepCounter();
    f.budget = rt.stepBudget();
    f.fuel = kJitFuel;
    const uint32_t pc = code.jit->run(f, 0);
    const uint32_t op = code.ops[pc];
    const bool done = op == OpReturn || op == OpReturnUndef;
    if (op == OpReturn) out = std::move(r[code.ops[pc + 1]]);
    else if (done) out = Value::undefined();
    for (uint32_t i = 0; i < n; ++i) r[i].~Value();
    return done;
}

// Runtime::get's and Runtime::has's walk up the chain (runtime.cc) where it calls nothing
// and makes nothing: false where it would (a proxy, a getter, properties made later, a
// String object's characters, a typed array's index, an arguments object), having found
// nothing. `want_value`: a get (an accessor is the caller's), else a has.
bool plainLookup(Object* o, const PropertyKey& key, bool want_value, Value* out, bool& found) {
    int depth = 0;
    for (Object* cur = o; cur; cur = cur->prototype) {
        // (One with its own made later has none but those: any other key isn't its own.)
        if (++depth > 64 || cur->cls == ObjectClass::Proxy || (cur->ownLater() && Object::isFunctionsOwn(key)) || cur->cls == ObjectClass::Arguments) return false;
        if (!key.isSymbol()) {
            if (cur->cls == ObjectClass::TypedArray || cur->cls == ObjectClass::String) return false;
            if (cur->cls == ObjectClass::Array || !cur->elements.empty()) {
                if (key.name == u"length" && cur->cls == ObjectClass::Array) {
                    found = true;
                    if (out) *out = Value::number(static_cast<double>(cur->elements.size()));
                    return true;
                }
                const int64_t i = arrayIndex(key.name);
                if (i >= 0 && static_cast<size_t>(i) < cur->elements.size() && !cur->elements[static_cast<size_t>(i)].isEmpty()) {
                    found = true;
                    if (out) *out = cur->elements[static_cast<size_t>(i)];
                    return true;
                }
            }
        }
        if (const Property* p = static_cast<const Object*>(cur)->own(key)) {
            if (want_value && (p->flags & kAccessor)) return false;
            found = true;
            if (out) *out = p->value;
            return true;
        }
    }
    if (want_value && isPrivateKey(key)) return false;   // (an error, Runtime::get's to give)
    found = false;
    if (out) *out = Value::undefined();
    return true;
}

// A key as toPropertyKey has it, where that converts nothing: a string, a symbol, a whole
// number in an array's range.
bool plainKey(const Value& k, PropertyKey& key) {
    if (k.isString()) {
        key = PropertyKey(k.stringRef());
        // Its hash, by the string itself, as it was the last time (each kept, so that it's
        // that string while it's here).
        struct Hashed {
            JSString s;
            size_t hash = 0;
        };
        thread_local Hashed last[64];
        const JSString& s = k.stringRef();
        Hashed& h = last[(reinterpret_cast<uintptr_t>(s.get()) >> 5) % 64];
        if (h.s == s) {
            key.hash = h.hash;
        } else if (s.length() <= 64) {
            h.hash = Object::keyHash(key);
            h.s = s;
        }
    }
    else if (k.isSymbol()) key = PropertyKey(k.asSymbol());
    else if (k.isNumber() && k.asNumber() >= 0 && k.asNumber() < 4294967295.0 && k.asNumber() == std::floor(k.asNumber()))
        key = PropertyKey(indexKey(static_cast<uint64_t>(k.asNumber())));
    else return false;
    return true;
}

// The JIT's calls out (jit::Helpers): each an instruction's fast path as runVm has it,
// false (nothing done) otherwise. Nothing here throws; only `call` and `make` call script.
// `l instanceof f` where nothing's called on the way: f a function (not a bound one) with
// no Symbol.hasInstance but Function.prototype's, its prototype a plain value, and no proxy
// up l's chain. False: something else, nothing done.
bool plainInstanceOf(Runtime& rt, const Value& l, const Value& fv, bool& is) {
    if (!fv.isObject()) return false;
    const Object* f = fv.asObject();
    if (f->cls != ObjectClass::Function || f->bound() || f->ownLater()) return false;
    thread_local const PropertyKey k_prototype(u"prototype");
    const PropertyKey k_has(rt.sym_has_instance);
    int depth = 0;
    for (const Object* cur = f; cur != rt.function_prototype; cur = cur->prototype) {
        if (!cur || ++depth > 16 || cur->cls == ObjectClass::Proxy) return false;
        if (!cur->ownLater() && cur->own(k_has)) return false;
    }
    const Property* own_has = std::as_const(*rt.function_prototype).own(k_has);
    if (!own_has || (own_has->flags & (kWritable | kConfigurable | kAccessor))) return false;   // (the built-in, for good)
    const Property* proto = f->own(k_prototype);
    if (!proto || (proto->flags & kAccessor) || !proto->value.isObject()) return false;
    is = false;
    if (!l.isObject()) return true;
    const Object* want = proto->value.asObject();
    if (l.asObject()->cls == ObjectClass::Proxy) return false;
    depth = 0;
    for (const Object* o = l.asObject()->prototype; o; o = rt.isListPrototype(o) ? rt.object_prototype : o->prototype) {
        if (o->cls == ObjectClass::Proxy || ++depth > 10000) return false;
        if (o == want) {
            is = true;
            break;
        }
    }
    return true;
}

// for-in's names, as an object holding them (its elements), for plain objects all the way
// up with no index keys (they'd come first, in order) and nothing enumerable inherited
// (no name to see twice). Null: not that, nothing made. (GTM's for-in loops took 3
// microseconds each.)
Object* plainForIn(Runtime& rt, const Value& subject) {
    if (!subject.isObject()) return nullptr;
    const Object* obj = subject.asObject();
    for (const Object* cur = obj; cur; cur = cur->prototype)
        if (!((cur->cls == ObjectClass::Ordinary || cur->cls == ObjectClass::Function || cur->cls == ObjectClass::Error) && cur->elements.empty() && !cur->ownLater()))
            return nullptr;
    bool ok = true;
    std::vector<Value> names;
    names.reserve(obj->shapedCount());
    obj->forEachOwn([&](const PropertyKey& k, const Property& p) {
        if (!ok || k.isSymbol()) return;
        if (k.name.size() && k.name[0] >= u'0' && k.name[0] <= u'9') ok = false;   // (maybe an index)
        else if (p.flags & kEnumerable) names.push_back(Value::string(k.name.str()));
    });
    for (const Object* cur = obj->prototype; cur && ok; cur = cur->prototype)
        cur->forEachOwn([&](const PropertyKey& k, const Property& p) {
            if (ok && !k.isSymbol() && (p.flags & kEnumerable)) ok = false;
        });
    if (!ok) return nullptr;
    Object* it = rt.allocate<Object>(nullptr, ObjectClass::Internal);
    it->elements = std::move(names);
    it->target = subject.asObject();
    // (Its shape as listed: while it's still that, none of the names has gone.)
    it->host = const_cast<Shape*>(obj->shape());
    return it;
}

// for-in's next name into `out`: those removed since they were listed are passed over
// (where that can be told with nothing called: `target`, the object, if it's no proxy).
// False: none left.
bool forInStep(Object* it, Value& out) {
    while (it->cursor < it->elements.size()) {
        const Value& name = it->elements[it->cursor++];
        if (it->target && name.isString() && !(it->host && it->target->shape() == it->host)) {
            bool found = false;
            if (plainLookup(it->target, PropertyKey(name.stringRef()), false, nullptr, found) && !found) continue;
        }
        out = name;
        return true;
    }
    return false;
}

// OpTypeIs: typeof v === the name k & 7 stands for (Runtime::typeOf's order), or !== (k & 8).
inline bool typeIsNamed(const Runtime& rt, const Value& v, uint32_t k) {
    uint32_t i = 0;
    switch (v.type()) {
        case Value::Type::Null: i = 1; break;
        case Value::Type::Boolean: i = 2; break;
        case Value::Type::Number: i = 3; break;
        case Value::Type::String: i = 4; break;
        case Value::Type::Symbol: i = 5; break;
        case Value::Type::BigInt: i = 6; break;
        case Value::Type::Object: i = v.asObject()->html_dda ? 0 : rt.isCallable(v) ? 7 : 1; break;
        default: break;
    }
    return (i == (k & 7)) != ((k & 8) != 0);
}

struct JitHelpers {
    static bool getElem(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        Value* r = c.r;
        const Value& base = r[o[2]];
        const Value& k = r[o[3]];
        if (!base.isObject()) {
            if (!base.isString()) return false;
            try {
                Value got;
                if (!stringElemFast(*c.rt, base, k, got)) return false;
                r[o[1]] = std::move(got);
                return true;
            } catch (...) {   // (out of memory)
                t_thrown = std::current_exception();
                c.thrown = true;
                return false;
            }
        }
        if (!k.isNumber()) return lookUp(r, o);
        const Object* a = base.asObject();
        const double d = k.asNumber();
        if (a->cls == ObjectClass::Array) {
            if (!(d >= 0 && d < static_cast<double>(a->elements.size()))) return lookUp(r, o);
            const auto i = static_cast<size_t>(d);
            if (static_cast<double>(i) != d || a->elements[i].isEmpty()) return lookUp(r, o);
            r[o[1]] = a->elements[i];
            return true;
        }
        if (a->cls == ObjectClass::TypedArray) {
            Value got;
            if (!typedGetFast(a, d, got)) return false;
            r[o[1]] = got;
            return true;
        }
        return lookUp(r, o);
    }
    // Whether an array has nothing at d, past its end or in a hole, nor anything it inherits
    // from an index of any kind: undefined, without making the index a key and looking for
    // it. (`words[i >>> 2] |= x` filling an array read past its end each fourth turn.)
    static bool noElement(const Object* a, double d) noexcept {
        if (a->cls != ObjectClass::Array || !(d >= 0 && d < 4294967295.0) || d != std::floor(d)) return false;
        if (d < static_cast<double>(a->elements.size()) && !a->elements[static_cast<size_t>(d)].isEmpty()) return false;
        int depth = 0;
        for (const Object* cur = a; cur; cur = cur->prototype) {
            if (++depth > 8 || !cur->shape() || cur->shape()->digitKeys() || (cur != a && !cur->elements.empty())) return false;
            if (cur->cls != ObjectClass::Array && cur->cls != ObjectClass::Ordinary) return false;
        }
        return true;
    }
    // o[k] by the walk up the chain (past an array's end, a hole, an object's key): what
    // Runtime::get finds, where that calls nothing.
    static bool lookUp(Value* r, const uint32_t* o) noexcept {
        const Value& base = r[o[2]];
        if (!base.isObject()) return false;
        if (r[o[3]].isNumber() && noElement(base.asObject(), r[o[3]].asNumber())) {
            r[o[1]] = Value::undefined();
            return true;
        }
        PropertyKey key;
        if (!plainKey(r[o[3]], key)) return false;
        Value got;
        bool found;
        if (!plainLookup(base.asObject(), key, true, &got, found)) return false;
        r[o[1]] = got;
        return true;
    }
    // `k in o` (OpBin's In), given the registers: o an object, k a string, a symbol or an
    // index; else the interpreter's (which throws, or converts).
    static bool has(void* p, const uint32_t* o) noexcept {
        Value* r = static_cast<Value*>(p);
        const Value& obj = r[o[3]];
        if (!obj.isObject()) return false;
        PropertyKey key;
        if (!plainKey(r[o[2]], key)) return false;
        bool found;
        if (!plainLookup(obj.asObject(), key, false, nullptr, found)) return false;
        r[o[1]].setBoolean(found);
        return true;
    }
    static bool setElem(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        Value* r = c.r;
        const Value& base = r[o[1]];
        const Value& k = r[o[2]];
        if (!base.isObject()) return false;
        if (!k.isNumber()) return setKeyed(c, base.asObject(), k, r[o[3]]);
        Object* a = base.asObject();
        const double d = k.asNumber();
        if (a->cls == ObjectClass::Array) {
            if (!a->extensible || !(d >= 0 && d < static_cast<double>(a->elements.size()))) return elementAdded(a, d, r[o[3]]);
            const auto i = static_cast<size_t>(d);
            if (static_cast<double>(i) != d || a->elements[i].isEmpty()) return elementAdded(a, d, r[o[3]]);
            a->elements[i] = r[o[3]];
            return true;
        }
        return a->cls == ObjectClass::TypedArray && typedSetFast(a, d, r[o[3]]);
    }
    // o[k] = v, k a string or a symbol, on an ordinary object: its own writable property
    // written, or a new one where nothing up the chain has a say (as Runtime::set ends).
    // A page's helper set every field of each new object so, `e[t] = n`. False: anything
    // else, nothing done.
    static bool setKeyed(JitCtx& c, Object* obj, const Value& k, const Value& v) noexcept {
        if (obj->cls != ObjectClass::Ordinary || obj->ownLater() || !obj->elements.empty() || !(k.isString() || k.isSymbol())) return false;
        try {
            const Shape* const before = obj->shape();
            VmCode::KeyedSets::Way* way = nullptr;
            if (k.isString() && before) {
                std::unique_ptr<VmCode::KeyedSets>& kept = c.code->keyed_sets;
                if (!kept) kept = std::make_unique<VmCode::KeyedSets>();
                JSString s = k.stringRef();
                way = &kept->of(s.get(), before);
                if (way->key == s && cachedSet(way->c, obj, v)) return true;
                way->key = std::move(s);
                way->c = {};
            }
            PropertyKey key;
            if (!plainKey(k, key) || !shapeKey(key) || isPrivateKey(key)) return false;
            if (Property* own = obj->own(key)) {
                if ((own->flags & (kAccessor | kWritable)) != kWritable) return false;
                own->value = v;
                if (way) setFind(obj, before, key, way->c);
                return true;
            }
            bool found = true;
            if (!obj->extensible || !plainLookup(obj, key, false, nullptr, found) || found) return false;
            obj->define(key, {v, nullptr, nullptr, kDefaultFlags});
            if (way) setFind(obj, before, key, way->c);
            return true;
        } catch (...) {   // (out of memory)
            t_thrown = std::current_exception();
            c.thrown = true;
            return false;
        }
    }
    // d += s, as runVm's OpAddInPlace: a string nothing else holds grows where it is.
    static bool addInPlace(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        Value& d = c.r[o[1]];
        const Value& s = c.r[o[2]];
        if (d.isObject() || s.isObject()) return false;
        try {
            if (d.isString() && s.isString() && d.stringUnshared()) {
                std::u16string& mine = d.mutableString();
                const std::u16string& more = s.asString();
                if (mine.size() + more.size() > (1u << 29)) return false;   // (the interpreter's to refuse)
                if (&mine == &more) mine += std::u16string(more);
                else mine += more;
            } else {
                d = c.in->binaryOp(Op::Add, d, s);
            }
            return true;
        } catch (...) {
            t_thrown = std::current_exception();
            c.thrown = true;
            return false;
        }
    }
    static bool loadFree(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        const uint32_t ni = o[2];
        Name* nm = c.code->nodes[ni];
        const VmCode::GlobalCache& g = c.code->globals[c.code->free_nodes.of(ni)];
        if (g.gen == c.rt->scope_gen && c.plain_global && c.global->elements.empty()) {
            const Property* prop = c.global->ownAt(g.pos, Interpreter::nameKey(nm), Interpreter::nameHash(nm));
            if (prop && !(prop->flags & kAccessor)) {
                c.r[o[1]] = prop->value;
                return true;
            }
        }
        if (Binding* b = c.in->cachedBinding(c.closure, nm); b && b->initialized) {
            c.code->places[ni] = {c.closure, b, c.rt->place_gen};
            c.r[o[1]] = b->value;
            return true;
        }
        return false;
    }
    // o.k = v the whole way (Runtime::set), and what it found, or added, remembered.
    // (Its values its own: a setter may change the registers.)
    static void setSlowly(Runtime& rt, VmCode& code, uint32_t set_at, const Value base, const PropertyKey& key, const Value v, bool strict) {
        Object* const obj = base.isObject() ? base.asObject() : nullptr;
        const Shape* before = obj ? obj->shape() : nullptr;
        noteLookup(obj && set_at < code.set_cache.size() && code.set_cache[set_at].shape ? "set: the slow way, cache on another" : "set: the slow way", obj, &key, &base);
        rt.set(base, key, v, strict);
        // What it found, or what it added, kept for the next time.
        if (obj && obj->shape() && !obj->ownLater() && shapeKey(key) &&
            (obj->cls == ObjectClass::Ordinary || obj->cls == ObjectClass::Function)) {
            VmCode::PropCache c;
            const ptrdiff_t at = obj->shape()->find(key, Object::keyHash(key));
            if (at >= 0 && before == obj->shape()) {
                c.shape = obj->shape();
                c.slot = static_cast<uint32_t>(at);
                rememberSet(code, set_at, c);
            } else if (at >= 0 && before && obj->shape()->parent() == before &&
                       static_cast<size_t>(at) + 1 == obj->shape()->count() && obj->slot(static_cast<size_t>(at)).flags == kDefaultFlags) {
                bool ok = true;
                Object* p = obj->prototype;
                const Shape* chain[3] = {};
                for (int i = 0; i < 3 && p; ++i, p = p->prototype) {
                    if (!p->shape() || p->ownLater()) ok = false;
                    chain[i] = p->shape();
                }
                if (ok && !p) {
                    c.added = obj->shape();
                    std::copy(chain, chain + 3, c.chain);
                    rememberSet(code, set_at, c);
                }
            }
        }
    }
    // A name from outside, and if that was a data property of the global object with nothing
    // in the way, where it was (cachedGlobal and loadFree read it from there).
    static Value findGlobal(Interpreter& in, VmCode& code, Env* closure, Object* global, bool plain_global, uint32_t ni) {
        Name* nm = code.nodes[ni];
        Object* with = nullptr;
        // (Not cached when a with scope was passed on the way: its object may have the
        // name later, and then it's that.)
        if (plain_global && global->elements.empty() && !in.findBinding(closure, nm->str, nullptr, nullptr, &with, in.nameHash(nm), nm) && !with &&
            nm->scope_hops != -2 && in.globalObject(closure) == global) {
            const ptrdiff_t at = global->ownPos(in.nameKey(nm), in.nameHash(nm));
            if (at >= 0)
                if (const Property* p = global->ownAt(static_cast<size_t>(at), in.nameKey(nm), in.nameHash(nm)); p && !(p->flags & kAccessor)) {
                    code.globals[code.free_nodes.of(ni)] = {in.rt_.scope_gen, static_cast<uint32_t>(at)};
                    return p->value;
                }
        }
        return in.lookup(closure, nm->str, in.nameHash(nm), nullptr, nm);
    }
    // An instruction whose fast path kept saying no, done whole, as the interpreter does it:
    // the function around it stays machine code. (youtube.com: more than half the calls
    // the interpreter ran were of functions left to it for one such place.) False: it threw, or
    // it's the interpreter's still (a name in a `with`).
    static bool wholly(void* p, const uint32_t* o) noexcept;
    // A closure's variable set. (A global's, or one that mayn't be: the interpreter's.)
    static bool storeFree(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        Binding* b = c.in->cachedBinding(c.closure, c.code->nodes[o[1]]);
        if (!b || !b->initialized || !b->is_mutable) return false;
        b->value = c.r[o[2]];
        return true;
    }
    // name += number. (A string's is the interpreter's.)
    static bool appendFree(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        const Value &a = c.r[o[3]], &b = c.r[o[4]];
        if (!a.isNumber() || !b.isNumber()) return false;
        Binding* to = c.in->cachedBinding(c.closure, c.code->nodes[o[2]]);
        if (!to || !to->initialized || !to->is_mutable) return false;
        const Value sum = Value::number(a.asNumber() + b.asNumber());
        to->value = sum;
        c.r[o[1]] = sum;
        return true;
    }
    static bool mod(void* p, const uint32_t* o) noexcept {
        Value* r = static_cast<JitCtx*>(p)->r;
        const Value &a = r[o[2]], &b = r[o[3]];
        if (!a.isNumber() || !b.isNumber()) return false;
        r[o[1]] = Value::number(numberMod(a.asNumber(), b.asNumber()));
        return true;
    }
    static bool imod(void* p, const uint32_t* o) noexcept {
        Value* r = static_cast<JitCtx*>(p)->r;
        const Value& a = r[o[2]];
        if (!a.isNumber()) return false;
        r[o[1]] = Value::number(numberMod(a.asNumber(), static_cast<double>(static_cast<int32_t>(o[3]))));
        return true;
    }
    static bool getNamed(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        const Value& v = c.r[o[2]];
        // An array's length and a string's (as Runtime::get has them: never a property).
        if (v.isString() || (v.isObject() && v.asObject()->cls == ObjectClass::Array)) {
            if (c.code->nodes[o[3]]->str == u"length") {
                c.r[o[1]] = Value::number(static_cast<double>(v.isString() ? v.stringLength() : v.asObject()->elements.size()));
                return true;
            }
        }
        if (o[3] >= c.code->get_cache.size()) return false;
        // A primitive's: its prototype's (the cache knows those as any object).
        Object* from = v.isObject() ? v.asObject() : v.isString() ? c.rt->string_prototype : v.isNumber() ? c.rt->number_prototype
                     : v.isBoolean() ? c.rt->boolean_prototype : nullptr;
        if (!from) return false;
        VmCode::PropCache& cache = c.code->get_cache[o[3]];
        const Property* prop = cachedGet(cache, from);
        // Another shape than the one remembered (a place that meets several): looked up
        // and remembered here, as the interpreter would, not left to it.
        if (!prop) {
            Name* m = c.code->nodes[o[3]];
            if (!m->key) m->key = std::make_unique<PropertyKey>(m->str);
            bool absent = false;
            prop = lookupCached(*c.code, o[3], from, *m->key, absent);
            if (absent) {
                c.r[o[1]] = Value::undefined();
                return true;
            }
            if (!prop) {
                // Not where shapes can say (a key they don't know, an object without one
                // on the way): by the walk up the chain, where that calls nothing.
                Value got;
                bool found;
                if (!plainLookup(from, *m->key, true, &got, found)) {
                    noteLookup("get: machine code gave up", from, m->key.get());
                    return false;
                }
                noteLookup("get: machine code walked up", from, m->key.get());
                c.r[o[1]] = got;
                return true;
            }
        }
        if (!prop) return false;
        if (prop->flags & kAccessor) return callGetter(c, o, prop->getter);
        c.r[o[1]] = prop->value;
        return true;
    }
    // OpClosure as runVm has it, in its scope (env_stack's last, as setEnv keeps it).
    static bool closure(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        try {
            Env* env = c.rt->env_stack.back();
            Node* fnode = fullNode(c.code->nodes[o[2]]);
            if (fnode->kind == N::FunctionExpr && !fnode->str.empty()) {
                // A named function expression sees its own name.
                Env* named = c.rt->allocate<Env>(env);
                Object* fn = c.in->makeFunction(fnode->fn, named, nullptr);
                Binding self{Value::object(fn), false, true};
                self.function_name = true;
                named->vars[fnode->str] = self;
                c.r[o[1]] = Value::object(fn);
            } else {
                c.r[o[1]] = Value::object(c.in->makeFunction(fnode->fn, env, nullptr));
            }
            return true;
        } catch (...) {
            t_thrown = std::current_exception();
            c.thrown = true;
            return false;
        }
    }
    // A template's text (OpTemplate), where making it calls nothing.
    static bool text(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        const Node* t = fullNode(c.code->nodes[o[2]]);
        const Value* const sub = c.r + o[3];
        size_t size = 0;
        for (size_t i = 0; i < t->kids.size(); ++i) {
            const Value* v = i % 2 == 0 ? nullptr : &sub[i / 2];
            if (v && (v->isObject() || v->isSymbol())) return false;
            size += !v ? t->kids[i]->str.size() : v->isString() ? v->asString().size() : 8;
        }
        try {
            std::u16string out;
            out.reserve(size);
            for (size_t i = 0; i < t->kids.size(); ++i)
                if (i % 2 == 0) out += t->kids[i]->str;
                else if (const Value& v = sub[i / 2]; v.isString()) out += v.asString();
                else out += *c.rt->toString(v);
            c.r[o[1]] = Value::string(std::move(out));
            return true;
        } catch (...) {
            t_thrown = std::current_exception();
            c.thrown = true;
            return false;
        }
    }
    // An object literal and its keys, as runVm makes them.
    static bool newObject(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        try {
            Object* obj = c.rt->newObject();
            obj->reserveProps(o[2]);
            c.r[o[1]] = Value::object(obj);
            return true;
        } catch (...) {
            t_thrown = std::current_exception();
            c.thrown = true;
            return false;
        }
    }
    static bool defineNamed(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        VmCode& code = *c.code;
        if (!c.r[o[1]].isObject()) return false;
        Object* obj = c.r[o[1]].asObject();
        // The same shape on from the same shape as the last time.
        if (const uint32_t at = code.set_nodes.of(o[2]); at < code.set_cache.size()) {
            const VmCode::PropCache& pc = code.set_cache[at];
            if (pc.added && obj->shape() == pc.added->parent()) {
                obj->addShaped(const_cast<Shape*>(pc.added), Property{c.r[o[3]]});
                return true;
            }
        }
        return false;   // (the interpreter's: it remembers the shape made)
    }
    // An array literal: from registers, or begun empty and pushed onto.
    static bool newArray(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        try {
            std::vector<Value> items(c.r + o[2], c.r + o[2] + o[3]);
            c.r[o[1]] = Value::object(c.rt->newArray(std::move(items)));
            return true;
        } catch (...) {
            t_thrown = std::current_exception();
            c.thrown = true;
            return false;
        }
    }
    static bool arrayNew(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        try {
            c.r[o[1]] = Value::object(c.rt->newArray({}));
            return true;
        } catch (...) {
            t_thrown = std::current_exception();
            c.thrown = true;
            return false;
        }
    }
    static bool arrayPush(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        try {
            c.r[o[1]].asObject()->elements.push_back(c.r[o[2]]);
            return true;
        } catch (...) {
            t_thrown = std::current_exception();
            c.thrown = true;
            return false;
        }
    }
    static bool arrayHole(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        try {
            c.r[o[1]].asObject()->elements.push_back(Value::empty());
            return true;
        } catch (...) {
            t_thrown = std::current_exception();
            c.thrown = true;
            return false;
        }
    }
    // arguments.length and arguments[k], while the arguments object isn't made (o[2]
    // empty): from the call's arguments. Else, or past them, the interpreter's.
    static bool argLen(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        if (!c.r[o[2]].isEmpty()) return false;
        c.r[o[1]].setNumber(static_cast<double>(c.args.size()));
        return true;
    }
    static bool argElem(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        const Value& k = c.r[o[3]];
        if (!c.r[o[2]].isEmpty() || !k.isNumber()) return false;
        const double d = k.asNumber();
        if (!(d >= 0 && d < static_cast<double>(c.args.size()))) return false;
        const auto i = static_cast<size_t>(d);
        if (static_cast<double>(i) != d) return false;
        c.r[o[1]] = c.args[i];
        return true;
    }
    // A property's getter called, as the interpreter's OpGetNamed does (`this` the value
    // read from). What it throws is kept for the machine code's caller to throw again.
    [[gnu::noinline]] static bool callGetter(JitCtx& c, const uint32_t* o, Object* getter) noexcept {
        if (!getter) {
            c.r[o[1]] = Value::undefined();
            return true;
        }
        try {
            c.in->here(c.code->nodes[o[3]]);
            Value got = c.rt->call(Value::object(getter), c.r[o[2]], {});
            c.r[o[1]] = std::move(got);
            return true;
        } catch (...) {
            t_thrown = std::current_exception();
            c.thrown = true;
            return false;
        }
    }
    // Given the registers, not a JitCtx: what a function that never calls out may use.
    // === and !== of what aren't both numbers (those are the machine code's).
    static bool strictEq(void* p, const uint32_t* o) noexcept {
        Value* r = static_cast<Value*>(p);
        r[o[1]].setBoolean(Runtime::strictEquals(r[o[2]], r[o[3]]) == (o[0] == OpBStrictEq));
        return true;
    }
    // == and !=, where neither side would be converted (no call can come of it).
    static bool looseEq(void* p, const uint32_t* o) noexcept {
        Value* r = static_cast<Value*>(p);
        const Value &a = r[o[2]], &b = r[o[3]];
        const auto nullish = [](const Value& v) { return v.isNull() || v.isUndefined() || (v.isObject() && v.asObject()->html_dda); };
        bool eq;
        if (a.type() == b.type() && !(a.isObject() && (a.asObject()->html_dda || b.asObject()->html_dda))) eq = Runtime::strictEquals(a, b);
        else if ((a.isNull() || a.isUndefined()) || (b.isNull() || b.isUndefined())) eq = nullish(a) && nullish(b);
        else return false;
        r[o[1]].setBoolean(eq == (o[0] == OpBEq));
        return true;
    }
    // A register as a boolean, what the machine code leaves (a string, a symbol, a BigInt): 1 or 0.
    static bool truthy(void* p, const uint32_t* o) noexcept {
        const Value& v = static_cast<Value*>(p)[o[1]];
        switch (v.type()) {
            case Value::Type::String: return !v.asString().empty();
            case Value::Type::BigInt: return v.bigintDigits().size() > 1;   // (a sign and no limbs is 0n)
            case Value::Type::Object: return !v.asObject()->html_dda;
            case Value::Type::Boolean: return v.asBoolean();
            case Value::Type::Number: return v.asNumber() != 0 && !std::isnan(v.asNumber());
            case Value::Type::Symbol: return true;
            default: return false;
        }
    }
    // Whether two registers are ===: 1 or 0 (for a jump on it).
    // <, >, <= and >= of two strings.
    static bool textOrder(void* p, const uint32_t* o) noexcept {
        Value* r = static_cast<Value*>(p);
        const Value &a = r[o[2]], &b = r[o[3]];
        if (!a.isString() || !b.isString()) return false;
        const int c = a.asString().compare(b.asString());
        r[o[1]].setBoolean(o[0] == OpBLt ? c < 0 : o[0] == OpBGt ? c > 0 : o[0] == OpBLe ? c <= 0 : c >= 0);
        return true;
    }
    static bool objSpread(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        const Value &to = c.r[o[1]], &from = c.r[o[2]];
        if (from.isNullish()) return true;
        if (!from.isObject() || !to.isObject() || !from.asObject()->plainOwn()) return false;
        to.asObject()->copyPlain(*from.asObject());
        return true;
    }
    static bool takeItems(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        return c.in->takeItems(c.r, o);
    }
    static bool same(void* p, const uint32_t* o) noexcept {
        Value* r = static_cast<Value*>(p);
        return Runtime::strictEquals(r[o[1]], r[o[2]]);
    }
    // A constant that's counted (a string) into a register, a reference taken.
    static void constant(void* to, uint64_t bits) noexcept {
        Value v;
        std::memcpy(static_cast<void*>(&v), &bits, sizeof v);
        *static_cast<Value*>(to) = v;
        const Value none;
        std::memcpy(static_cast<void*>(&v), static_cast<const void*>(&none), sizeof v);   // (not ours to let go of)
    }
    static bool typeOf(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        c.r[o[1]] = c.rt->typeOf(c.r[o[2]]);
        return true;
    }
    static bool instanceOf(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        bool is;
        if (!plainInstanceOf(*c.rt, c.r[o[2]], c.r[o[3]], is)) return false;
        c.r[o[1]].setBoolean(is);
        return true;
    }
    static bool forInPrep(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        Object* names = plainForIn(*c.rt, c.r[o[2]]);
        if (!names) return false;
        c.r[o[1]] = Value::object(names);
        return true;
    }
    static bool forInNext(void* p, const uint32_t* o) noexcept {
        Value* r = static_cast<JitCtx*>(p)->r;
        return forInStep(r[o[1]].asObject(), r[o[2]]);
    }
    // for-of's record for an array read directly, as OpIterGet packs it.
    static bool iterGet(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        if (!c.in->plainlyIterated(c.r[o[2]])) return false;
        Object* array = c.r[o[2]].asObject();
        Object* h = c.rt->allocate<Object>(nullptr, ObjectClass::Internal);
        h->target = array;
        c.r[o[1]] = Value::object(h);
        return true;
    }
    // Its next item (the machine code has seen there is one, and nothing else to do).
    static bool iterNext(void* p, const uint32_t* o) noexcept {
        Value* r = static_cast<JitCtx*>(p)->r;
        Object* h = r[o[1]].asObject();
        const Object* array = h->target;
        if (!array || h->iter_kind || h->cursor >= array->elements.size()) return false;
        const Value& e = array->elements[h->cursor++];
        r[o[2]] = e.isEmpty() ? Value::undefined() : e;
        return true;
    }
    static bool typeIs(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        c.r[o[1]].setBoolean(typeIsNamed(*c.rt, c.r[o[2]], o[3]));
        return true;
    }
    static bool logicalNot(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        c.r[o[1]].setBoolean(!c.rt->toBoolean(c.r[o[2]]));
        return true;
    }
    static bool setNamed(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        Object* obj = c.r[o[1]].isObject() ? c.r[o[1]].asObject() : nullptr;
        const uint32_t at = c.code->set_nodes.of(o[2]);
        if (!obj || at >= c.code->set_cache.size()) return false;
        const VmCode::PropCache& pc = c.code->set_cache[at];
        if (!pc.shape || obj->shape() != pc.shape || obj->ownLater()) {
            if (!cachedAdd(pc, obj)) return moreSet(*c.code, at, obj, c.r[o[3]]) || setNamedOwn(c, obj, o);
            obj->addShaped(const_cast<Shape*>(pc.added), Property{c.r[o[3]]});
            return true;
        }
        Property& prop = obj->slot(pc.slot);
        if ((prop.flags & (kAccessor | kWritable)) != kWritable) return false;
        prop.value = c.r[o[3]];
        return true;
    }
    // Set where the cache's shape isn't o's (a place that meets several): an own property
    // that's there and writable, found and remembered here, as the interpreter would.
    static bool setNamedOwn(JitCtx& c, Object* obj, const uint32_t* o) noexcept {
        const Name* m = c.code->nodes[o[2]];
        if (!m->key || !obj->shape() || obj->ownLater() || !shapeKey(*m->key) ||
            (obj->cls != ObjectClass::Ordinary && obj->cls != ObjectClass::Function))
            return false;
        const ptrdiff_t at = obj->shape()->find(*m->key, Object::keyHash(*m->key));
        if (at < 0) return false;
        Property& prop = obj->slot(static_cast<size_t>(at));
        if ((prop.flags & (kAccessor | kWritable)) != kWritable) return false;
        VmCode::PropCache found;
        found.shape = obj->shape();
        found.slot = static_cast<uint32_t>(at);
        rememberSet(*c.code, c.code->set_nodes.of(o[2]), found);
        prop.value = c.r[o[3]];
        return true;
    }
    // A scope variable (as runVm's cap): so many scopes out, at its place there.
    static Binding& cap(const JitCtx& c, uint32_t arg) noexcept {
        Env* e = c.rt->env_stack.back();   // (runVm's env, as setEnv keeps it there)
        for (uint32_t hops = arg >> 24; hops > 0; --hops) e = e->outer;
        return e->vars.entryAt(arg & 0xFFFFFF)->second;
    }
    static bool loadCap(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        const Binding& b = cap(c, o[2]);
        if (!b.initialized) return false;
        c.r[o[1]] = b.value;
        return true;
    }
    static bool storeCap(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        Binding& b = cap(c, o[1]);
        if (!b.initialized) return false;
        b.value = c.r[o[2]];
        return true;
    }
    static bool initCap(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        Binding& b = cap(c, o[1]);
        b.value = c.r[o[2]];
        b.initialized = true;
        return true;
    }
    static bool loadCallee(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        const uint32_t as_free[] = {OpLoadFree, o[1], o[3]};
        if (!loadFree(p, as_free)) return false;
        c.r[o[2]] = Value::undefined();
        return true;
    }
    static bool loadThis(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        if (c.this_known) {
            c.r[o[1]] = c.this_value;
            return true;
        }
        if (!c.arrow) return false;
        const Env* e = c.in->functionEnv(c.closure);
        if (!e || (!e->global_object && !e->this_initialized)) return false;
        c.r[o[1]] = e->global_object ? Value::object(e->global_object) : e->this_value;
        return true;
    }
    // A compiled function, as OpCall and OpNew go straight into one: its code, or null.
    static VmCode* compiled(const Object* f) {
        if (f->cls != ObjectClass::Function || !f->code || f->native || f->bound()) return nullptr;
        FunctionInfo* info = f->code->info;
        return info->is_async || info->is_generator ? nullptr : vmCodeFor(info);
    }
    // A call from machine code to a function that's all machine code (VmCode::light): what
    // callCompiled and runLight do, in one, with what the caller's frame has already looked
    // up (the step counter, the strings, the global object, this thread's call stack).
    // Nothing a call keeps is left out: the depth, the error's stack, a safe point for the
    // collector, the closure as a root, the registers let go of however it ends.
    static Value lightCall(JitCtx& up, Object* f, VmCode& code, const Value& this_in, const std::span<const Value>& args, Object* new_target) {
        Runtime& rt = *up.rt;
        if (rt.call_depth >= Runtime::kMaxCallDepth) rt.throwError("RangeError", "too much recursion");
        FunctionInfo* const info = f->code->info;
        Env* const closure = f->code->closure;
        const uint32_t n = code.nregs;
        struct Leave {
            Runtime& rt;
            std::vector<CallFrame>& calls;
            size_t depth;
            Value* r = nullptr;
            uint32_t n = 0;
            bool env = false;
            ~Leave() {
                if (env) rt.env_stack.pop_back();
                for (uint32_t i = 0; i < n; ++i) r[i].~Value();
                if (calls.size() > depth) calls.resize(depth);
                --rt.call_depth;
            }
        } leave{rt, *up.calls, up.calls->size()};
        ++rt.call_depth;
        if (leave.depth < 4096) up.calls->push_back({*up.site, &info->name});
        rt.safePoint();
        if (stackTooDeep(rt, static_cast<char*>(__builtin_frame_address(0)))) rt.throwError("RangeError", "too much recursion");
        const jit::Code* const jit = code.jit.get();   // (kept: a call further in may make it again)
        rt.env_stack.push_back(closure);
        leave.env = true;
        Value* const r = static_cast<Value*>(alloca(sizeof(Value) * n));
        const size_t na = std::min<size_t>(args.size(), code.nparams);
        for (size_t i = 0; i < na; ++i) new (&r[i]) Value(args[i]);
        for (size_t i = na; i < n; ++i) new (&r[i]) Value();
        leave.r = r;
        leave.n = n;
        Interpreter callee(rt, f->code->program);
        Value made;
        if (new_target) made = Value::object(newThis(rt, code, new_target));
        jit::Frame jf = *up.frame;
        jf.r = r;
        jf.site = kNone;
        jf.fuel = kJitFuel;
        jf.closure = closure;
        JitCtx c;
        c.in = &callee;
        c.rt = &rt;
        c.code = &code;
        c.closure = closure;
        c.global = up.global;
        c.plain_global = up.plain_global;
        c.r = r;
        c.setThis(info, new_target ? made : this_in);
        c.args = args;
        c.frame = &jf;
        c.site = up.site;
        c.calls = up.calls;
        c.floor = up.floor;
        c.global_value = up.global_value;
        jf.ctx = &c;
        const uint32_t pc = jit->run(jf, 0);
        if (!c.thrown) {
            const uint32_t op = code.ops[pc];
            if (op == OpReturn) {
                Value& v = r[code.ops[pc + 1]];
                if (new_target && !v.isObject()) return made;
                return std::move(v);
            }
            if (op == OpReturnUndef) return made;
        }
        return lightStopped(callee, f, code, jit, jf, c, pc, made, this_in, args, new_target);
    }
    static bool stopped(void* p, const uint32_t* o, void* record, uint32_t pc) noexcept;
    // A direct `new`'s object: 0 where its prototype has to be asked for (made later, a getter).
    static uint64_t made(void* p, void* code, const void* fn) noexcept {
        Runtime& rt = *static_cast<JitCtx*>(p)->rt;
        Object* const f = static_cast<const Value*>(fn)->asObject();
        VmCode& mine = *static_cast<VmCode*>(code);
        if (f->ownLater()) return 0;
        if (!f->shape() || f->shape() != mine.ctor_shape) {
            thread_local const PropertyKey key{u"prototype"};
            const ptrdiff_t at = f->shape() ? f->shape()->find(key, Object::keyHash(key)) : -1;
            if (at < 0) return 0;
            mine.ctor_shape = f->shape();
            mine.ctor_slot = static_cast<uint32_t>(at);
        }
        const Property& own = f->slot(mine.ctor_slot);
        if (own.flags & kAccessor) return 0;
        try {
            const Value v = Value::object(newThisOf(rt, mine, own.value));
            uint64_t bits;
            std::memcpy(&bits, static_cast<const void*>(&v), sizeof bits);
            return bits;
        } catch (...) {
            return 0;   // (short of memory: the helper's to say)
        }
    }
    // It stopped short of a return: the interpreter goes on from there (as runLight).
    [[gnu::noinline]] static Value lightStopped(Interpreter& callee, Object* f, VmCode& code, const jit::Code* jit, const jit::Frame& jf, const JitCtx& c, uint32_t pc,
                                                const Value& made, const Value& this_in, const std::span<const Value>& args, Object* new_target);
    static bool call(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        Value* r = c.r;
        const Value& fn = r[o[2]];
        if (!fn.isObject()) return false;
        Object* f = fn.asObject();
        if (charCodeAtFast(*c.rt, f, r, o)) return true;
        try {
            const std::span<const Value> args(r + o[4], o[5]);
            VmCode* const code = f->class_constructor ? nullptr : compiled(f);
            // (One that's pure throws nothing: no place to report is kept for it.)
            if (code && c.code->inline_notes) [[unlikely]]
                considerInline(*c.code, static_cast<uint32_t>(o - c.code->ops.data()), f, *code, c.in->prog_.get());
            if (code && code->pure && callPure(*c.rt, *code, args, r[o[1]])) return true;
            c.in->here(c.code->nodes[o[6]]);
            if (code) {
                if (c.frame->fuel <= 0) c.frame->fuel = kJitFuel;   // (the call's a safe point: direct calls again)
                r[o[1]] = Interpreter::light(*code, f->code->info, nullptr) ? lightCall(c, f, *code, r[o[3]], args, nullptr)
                                                                                      : c.in->callCompiled(f, *code, r[o[3]], args);
                return true;
            }
            if (f->cls != ObjectClass::Function || !f->native || f->bound() || c.rt->call_depth >= Runtime::kMaxCallDepth) return false;
            Runtime& rt = *c.rt;
            ++rt.call_depth;
            struct Down {
                Runtime& rt;
                Object* saved;
                ~Down() {
                    --rt.call_depth;
                    rt.construct_target = saved;
                }
            } down{rt, rt.construct_target};
            rt.construct_target = nullptr;   // (called, not constructed)
            if (f->gc_safe) {
                r[o[1]] = f->native(rt, r[o[3]], args);
            } else {
                Runtime::NoGc no_gc(rt);
                r[o[1]] = f->native(rt, r[o[3]], args);
            }
            return true;
        } catch (...) {
            t_thrown = std::current_exception();
            c.thrown = true;
            return false;
        }
    }
    static bool make(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        Value* r = c.r;
        const Value& fn = r[o[2]];
        if (!fn.isObject() || !c.rt->isConstructor(fn)) return false;
        Object* f = fn.asObject();
        try {
            c.in->here(c.code->nodes[o[5]]);
            VmCode* code = compiled(f);
            if (!code) return false;
            const FunctionInfo* const info = f->code->info;
            if (c.code->inline_notes && !info->derived && info->fields.empty()) [[unlikely]]
                considerInline(*c.code, static_cast<uint32_t>(o - c.code->ops.data()), f, *code, c.in->prog_.get());
            if (c.frame->fuel <= 0) c.frame->fuel = kJitFuel;
            const std::span<const Value> args(r + o[3], o[4]);
            Value v = Interpreter::light(*code, f->code->info, f) ? lightCall(c, f, *code, Value::undefined(), args, f)
                                                                            : c.in->callCompiled(f, *code, Value::undefined(), args, f);
            if (v.isObject())
                code->ctor_props = std::max<uint32_t>(code->ctor_props, std::min<uint32_t>(static_cast<uint32_t>(v.asObject()->shapedCount()), 32));
            r[o[1]] = std::move(v);
            return true;
        } catch (...) {
            t_thrown = std::current_exception();
            c.thrown = true;
            return false;
        }
    }
    static bool mov(void* p, const uint32_t* o) noexcept {
        JitCtx& c = *static_cast<JitCtx*>(p);
        c.r[o[1]] = c.r[o[2]];
        return true;
    }
};

// Where the machine code finds a string's methods.
void stringsFor(jit::Frame& f, const Runtime& rt) {
    f.string_proto = rt.string_prototype;
    if (!rt.string_char_code_at) return;
    const Value v = Value::object(rt.string_char_code_at);
    std::memcpy(&f.char_code_at, static_cast<const void*>(&v), sizeof f.char_code_at);
}

// runVm's machine code state, made when it's first gone into.
struct JitState {
    jit::Frame f;
    JitCtx c;
};

struct JitEntry {
    Interpreter* in;
    std::optional<JitState>* state;
    VmCode* code;
    Env* closure;
    Object* global;
    bool plain_global;
    Value* r;
    ThrowSite* site;
    Program* prog;
    const FunctionInfo* info;
    const Value* this_value;   // (null: not known yet)
    std::span<const Value> args;

    // Where errors are reported from: the statement machine code ran last, if any.
    static void siteAt(const jit::Frame& jf, const VmCode& code, const Program* prog, ThrowSite& site) {
        if (jf.site == kNone) return;
        const Name* n = code.nodes[code.ops[jf.site + 1]];
        site.url = &prog->url;
        site.line_starts = &prog->line_starts;
        site.line = n->line;
        site.offset = n->offset;
    }
    // Into the machine code at pc, and back: where it stopped (the interpreter's to run).
    [[gnu::noinline]] static uint32_t enter(const JitEntry& e, uint32_t pc);
};

uint32_t JitEntry::enter(const JitEntry& e, uint32_t pc) {
    std::optional<JitState>& st = *e.state;
    VmCode& code = *e.code;
    if (!st) {
        st.emplace();
        st->f.r = e.r;
        st->f.steps = e.in->rt_.stepCounter();
        st->f.budget = e.in->rt_.stepBudget();
        st->f.fuel = kJitFuel;
        st->c = JitCtx{e.in, &e.in->rt_, &code, e.closure, e.global, e.plain_global, e.r};
        if (e.this_value) st->c.setThis(e.info, *e.this_value);
        st->c.args = e.args;
        st->f.ctx = &st->c;
        st->f.closure = e.closure;
        st->f.places = &e.in->rt_.place_gen;
        stringsFor(st->f, e.in->rt_);
        st->c.share(st->f);
    }
    jit::Frame& jf = st->f;
    jf.site = kNone;
    if (jit::stats()) jit::noteExit(256 + code.ops[pc]);
    const jit::Code* const jit = code.jit.get();   // (a call further in may make it again, or none)
    pc = jit->run(jf, pc);
    siteAt(jf, code, e.prog, *e.site);   // (the last statement it ran)
    if (st->c.thrown) return pc;         // (goIn throws it again)
    if (jit::stats()) jit::noteExit(code.ops[pc]);
    if (jit->fast(pc)) [[unlikely]] {
        if (jit == code.jit.get()) jitMissed(code, pc, static_cast<Opc>(code.ops[pc]));
        jf.fuel = kJitFuel;
    }
    return pc;
}

bool JitHelpers::wholly(void* p, const uint32_t* o) noexcept {
    JitCtx& c = *static_cast<JitCtx*>(p);
    Value* const r = c.r;
    Runtime& rt = *c.rt;
    const auto keyOf = [&](uint32_t node) -> const PropertyKey& {
        Name* m = c.code->nodes[node];
        if (!m->key) m->key = std::make_unique<PropertyKey>(m->str);
        return *m->key;
    };
    const Opc op = static_cast<Opc>(o[0]);
    // The short way first; what threw there has.
    bool done = false;
    switch (op) {
        case OpGetNamed: done = getNamed(p, o); break;
        case OpSetNamed: done = setNamed(p, o); break;
        case OpGetElem: done = getElem(p, o); break;
        case OpSetElem: done = setElem(p, o); break;
        case OpLoadFree: done = loadFree(p, o); break;
        case OpLoadCallee: done = loadCallee(p, o); break;
        case OpBEq: case OpBNe: done = looseEq(r, o); break;
        default: break;
    }
    if (done || c.thrown) return done;
    try {
        JitEntry::siteAt(*c.frame, *c.code, c.in->prog_.get(), *c.site);   // (an error made here says where)
        switch (op) {
            case OpGetNamed: {
                const Value base = r[o[2]];
                Value got = rt.get(base, keyOf(o[3]));
                r[o[1]] = std::move(got);
                return true;
            }
            case OpSetNamed:
                setSlowly(rt, *c.code, c.code->set_nodes.of(o[2]), r[o[1]], keyOf(o[2]), r[o[3]], c.code->strict);
                return true;
            case OpGetElem: {
                const Value base = r[o[2]], k = r[o[3]];
                Value got = rt.get(base, rt.toPropertyKey(k));
                r[o[1]] = std::move(got);
                return true;
            }
            case OpSetElem: {
                const Value base = r[o[1]], k = r[o[2]], v = r[o[3]];
                rt.set(base, rt.toPropertyKey(k), v, c.code->strict);
                return true;
            }
            case OpLoadFree: case OpLoadCallee: {
                const uint32_t ni = op == OpLoadFree ? o[2] : o[3];
                Object* with = nullptr;
                if (!c.in->findBinding(c.closure, c.code->nodes[ni]->str, nullptr, nullptr, &with) && with) return false;
                Value got = findGlobal(*c.in, *c.code, c.closure, c.global, c.plain_global, ni);
                r[o[1]] = std::move(got);
                if (op == OpLoadCallee) r[o[2]] = Value::undefined();
                return true;
            }
            case OpBAdd: case OpBEq: case OpBNe: {
                const Value a = r[o[2]], b = r[o[3]];
                Value got = c.in->binaryOp(op == OpBAdd ? Op::Add : op == OpBEq ? Op::Eq : Op::Ne, a, b);
                r[o[1]] = std::move(got);
                return true;
            }
            default: return false;
        }
    } catch (...) {
        t_thrown = std::current_exception();
        c.thrown = true;
        return false;
    }
}

namespace {
const jit::Helpers& jitHelpers() {
    static const jit::Helpers h = [] {
        jit::Helpers x;
        x.get_elem = &JitHelpers::getElem;
        x.set_elem = &JitHelpers::setElem;
        x.load_free = &JitHelpers::loadFree;
        x.get_named = &JitHelpers::getNamed;
        x.set_named = &JitHelpers::setNamed;
        x.load_cap = &JitHelpers::loadCap;
        x.store_cap = &JitHelpers::storeCap;
        x.init_cap = &JitHelpers::initCap;
        x.mov = &JitHelpers::mov;
        x.call = &JitHelpers::call;
        x.stopped = &JitHelpers::stopped;
        x.made = &JitHelpers::made;
        x.make = &JitHelpers::make;
        x.load_callee = &JitHelpers::loadCallee;
        x.load_this = &JitHelpers::loadThis;
        x.type_of = &JitHelpers::typeOf;
        x.type_is = &JitHelpers::typeIs;
        x.instance_of = &JitHelpers::instanceOf;
        x.for_in_prep = &JitHelpers::forInPrep;
        x.for_in_next = &JitHelpers::forInNext;
        x.iter_get = &JitHelpers::iterGet;
        x.iter_next = &JitHelpers::iterNext;
        x.strict_eq = &JitHelpers::strictEq;
        x.loose_eq = &JitHelpers::looseEq;
        x.same = &JitHelpers::same;
        x.truthy = &JitHelpers::truthy;
        x.closure = &JitHelpers::closure;
        x.new_object = &JitHelpers::newObject;
        x.define_named = &JitHelpers::defineNamed;
        x.new_array = &JitHelpers::newArray;
        x.array_new = &JitHelpers::arrayNew;
        x.array_push = &JitHelpers::arrayPush;
        x.array_hole = &JitHelpers::arrayHole;
        x.arg_len = &JitHelpers::argLen;
        x.arg_elem = &JitHelpers::argElem;
        x.has = &JitHelpers::has;
        x.constant = &JitHelpers::constant;
        x.logical_not = &JitHelpers::logicalNot;
        x.text = &JitHelpers::text;
        x.take_items = &JitHelpers::takeItems;
        x.obj_spread = &JitHelpers::objSpread;
        x.text_order = &JitHelpers::textOrder;
        x.store_free = &JitHelpers::storeFree;
        x.append_free = &JitHelpers::appendFree;
        x.mod = &JitHelpers::mod;
        x.imod = &JitHelpers::imod;
        x.wholly = &JitHelpers::wholly;
        x.add_in_place = &JitHelpers::addInPlace;
        return x;
    }();
    return h;
}
}  // namespace

// What a call costs beyond its work, kept small: the function's scope and registers, the
// machine code, its result. When that stops short of a return, runVm goes on from there.
Value Interpreter::runLight(Object* f, VmCode& code, const Value& this_in, const std::span<const Value>& args, Object* new_target) {
    if (stackTooDeep(rt_, static_cast<char*>(__builtin_frame_address(0)))) rt_.throwError("RangeError", "too much recursion");
    // (Kept: a call further in may make it again, or find it isn't worth making.)
    const jit::Code* const jit = code.jit.get();
    Env* const closure = f->code->closure;
    rt_.env_stack.push_back(closure);
    const uint32_t n = code.nregs;
    Value* const r = static_cast<Value*>(alloca(sizeof(Value) * n));
    const size_t na = std::min<size_t>(args.size(), code.nparams);
    for (size_t i = 0; i < na; ++i) new (&r[i]) Value(args[i]);
    for (size_t i = na; i < n; ++i) new (&r[i]) Value();
    struct Leave {
        Runtime& rt;
        Value* r;
        uint32_t n;
        ~Leave() {
            rt.env_stack.pop_back();
            for (uint32_t i = 0; i < n; ++i) r[i].~Value();
        }
    } leave{rt_, r, n};
    Value made;
    if (new_target) made = Value::object(newThis(rt_, code, new_target));
    Object* const global = rt_.global();
    JitState st;
    st.f.r = r;
    st.f.steps = rt_.stepCounter();
    st.f.budget = rt_.stepBudget();
    st.f.fuel = kJitFuel;
    st.f.ctx = &st.c;
    st.f.closure = closure;
    st.f.places = &rt_.place_gen;
    stringsFor(st.f, rt_);
    st.c.in = this;
    st.c.rt = &rt_;
    st.c.code = &code;
    st.c.closure = closure;
    st.c.global = global;
    st.c.plain_global = global->cls == ObjectClass::Ordinary || global->cls == ObjectClass::Function;
    st.c.r = r;
    st.c.setThis(f->code->info, new_target ? made : this_in);
    st.c.args = args;
    st.c.share(st.f);
    const uint32_t pc = jit->run(st.f, 0);
    if (!st.c.thrown) {
        const uint32_t op = code.ops[pc];
        if (op == OpReturn) {
            Value& v = r[code.ops[pc + 1]];
            if (new_target && !v.isObject()) return made;
            return std::move(v);
        }
        if (op == OpReturnUndef) return made;   // (undefined, unless it's a constructor)
    }
    JitEntry::siteAt(st.f, code, prog_.get(), throwSite());
    if (st.c.thrown) {
        if (code.handlers.empty()) throwAgain();
    } else if (jit == code.jit.get() && jit->fast(pc)) {
        jitMissed(code, pc, static_cast<Opc>(code.ops[pc]));
    }
    const VmResume from{r, pc, st.c.thrown, made};
    return runVm(f, code, this_in, args, new_target, &from);
}

Value JitHelpers::lightStopped(Interpreter& callee, Object* f, VmCode& code, const jit::Code* jit, const jit::Frame& jf, const JitCtx& c, uint32_t pc, const Value& made,
                               const Value& this_in, const std::span<const Value>& args, Object* new_target) {
    JitEntry::siteAt(jf, code, callee.prog_.get(), *c.site);
    // A return that came through a `finally`, none further out: that's its end.
    if (const uint32_t* o = code.ops.data() + pc; !c.thrown && o[0] == OpEndFinally && o[3] == kNone && c.r[o[1]].asNumber() == kFinReturn) {
        Value& v = c.r[o[2]];
        if (new_target && !v.isObject()) return made;
        return std::move(v);
    }
    if (c.thrown) {
        if (code.handlers.empty()) throwAgain();
    } else if (jit && jit == code.jit.get() && jit->fast(pc)) {   // (none: a call further in found it not worth making)
        jitMissed(code, pc, static_cast<Opc>(code.ops[pc]));
    }
    callee.owns_scopes_ = Interpreter::ownsScopes(f->code->info);
    callee.owned_base_ = callee.rt_.owned_stack.size();
    const Interpreter::VmResume from{c.r, pc, c.thrown, made};
    return callee.runVm(f, code, this_in, args, new_target, &from);
}

// (The record is a JitState the caller's machine code wrote, its registers before it.)
bool JitHelpers::stopped(void* p, const uint32_t* o, void* record, uint32_t pc) noexcept {
    JitCtx& up = *static_cast<JitCtx*>(p);
    JitState& st = *static_cast<JitState*>(record);
    Runtime& rt = *up.rt;
    VmCode& code = *st.c.code;
    Object* const f = up.r[o[2]].asObject();
    bool ok = false;
    try {
        Interpreter callee(rt, f->code->program);
        const bool make = o[0] == OpNew;
        const Value made = make ? st.c.this_value : Value();
        Value v = lightStopped(callee, f, code, code.jit.get(), st.f, st.c, pc, made, make ? made : up.r[o[3]], st.c.args, make ? f : nullptr);
        up.r[o[1]] = std::move(v);
        ok = true;
    } catch (...) {
        t_thrown = std::current_exception();
        up.thrown = true;
    }
    for (uint32_t i = 0; i < code.nregs; ++i) st.f.r[i].~Value();
    rt.env_stack.pop_back();
    if (!up.calls->empty()) up.calls->pop_back();
    --rt.call_depth;
    up.frame->fuel = st.f.fuel > 0 ? st.f.fuel : kJitFuel;
    return ok;
}

namespace {
void directLayout(jit::DirectLayout& x) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
    x.record = sizeof(JitState);
    x.ctx = offsetof(JitState, c);
    x.in = offsetof(JitCtx, in);
    x.rt = offsetof(JitCtx, rt);
    x.code = offsetof(JitCtx, code);
    x.closure = offsetof(JitCtx, closure);
    x.global = offsetof(JitCtx, global);
    x.plain_global = offsetof(JitCtx, plain_global);
    x.r = offsetof(JitCtx, r);
    x.flags = offsetof(JitCtx, this_known);
    x.this_value = offsetof(JitCtx, this_value);
    x.args = offsetof(JitCtx, args);
    x.frame = offsetof(JitCtx, frame);
    x.site = offsetof(JitCtx, site);
    x.calls = offsetof(JitCtx, calls);
    x.floor = offsetof(JitCtx, floor);
    x.global_value = offsetof(JitCtx, global_value);
    x.rt_depth = offsetof(Runtime, call_depth);
    x.rt_envs = offsetof(Runtime, env_stack);
    x.code_fn = offsetof(VmCode, direct_fn);
    x.code_at = offsetof(VmCode, direct_at);
    x.code_ops = offsetof(VmCode, ops);
    // (Written a word at a time: what's beside each is its own, or written after.)
    static_assert(offsetof(JitState, f) == 0 && offsetof(JitCtx, r) == offsetof(JitCtx, plain_global) + 8);
    static_assert(offsetof(JitCtx, arrow) == offsetof(JitCtx, this_known) + 1 && offsetof(JitCtx, thrown) == offsetof(JitCtx, this_known) + 2 &&
                  offsetof(JitCtx, this_value) >= offsetof(JitCtx, this_known) + 4);
    static_assert(sizeof(CallFrame) == 32 && offsetof(CallFrame, site) == 0 && offsetof(CallFrame, name) == 24);
    static_assert(offsetof(ThrowSite, url) == 0 && offsetof(ThrowSite, line_starts) == 8 && offsetof(ThrowSite, line) == 16 && offsetof(ThrowSite, offset) == 20);
#pragma clang diagnostic pop
    x.max_depth = static_cast<uint32_t>(std::min<size_t>(Runtime::kMaxCallDepth, 4000));   // (the error's stack takes 4096)
    // (A vector: where it begins, ends, and its room ends; a span: where, how many.)
    const auto vectorAs = [](const auto& v) {
        const void* ends[3];
        static_assert(sizeof v == sizeof ends);
        std::memcpy(ends, static_cast<const void*>(&v), sizeof ends);
        return ends[0] == v.data() && ends[1] == v.data() + v.size() && ends[2] == v.data() + v.capacity();
    };
    std::vector<Env*> envs(3);
    envs.reserve(8);
    std::vector<CallFrame> calls(3);
    calls.reserve(8);
    std::vector<uint32_t> ops(3);
    ops.reserve(8);
    const Value two[2];
    const std::span<const Value> span(two);
    uint64_t words[2];
    static_assert(sizeof span == sizeof words);
    std::memcpy(words, static_cast<const void*>(&span), sizeof words);
    x.known = vectorAs(envs) && vectorAs(calls) && vectorAs(ops) && words[0] == reinterpret_cast<uint64_t>(two) && words[1] == 2;
}
}  // namespace

bool Interpreter::plainlyIterated(const Value& v) const noexcept {
    if (!v.isObject()) return false;
    const Object* const a = v.asObject();
    if (a->cls != ObjectClass::Array || a->prototype != rt_.array_prototype) return false;
    // (Its own iterator, or Array.prototype's changed: by those.)
    const PropertyKey key(rt_.sym_iterator);
    if (a->own(key)) return false;
    const Property* const p = std::as_const(*rt_.array_prototype).own(key);
    return p && !(p->flags & kAccessor) && p->value.isObject() && p->value.asObject() == rt_.array_values_;
}

bool Interpreter::takeItems(Value* r, const uint32_t* o) noexcept {
    const Value& v = r[o[2]];
    if (!plainlyIterated(v)) return false;
    const std::vector<Value>& from = v.asObject()->elements;
    for (uint32_t i = 0; i < o[3]; ++i) r[o[1] + i] = i < from.size() && !from[i].isEmpty() ? from[i] : Value::undefined();
    return true;
}

Value Interpreter::runVm(Object* f, VmCode& code, const Value& this_in, std::span<const Value> args, Object* new_target, const VmResume* from) {
    // As deep as the tree-walker lets calls go, and no deeper than the stack.
    struct Depth {
        Runtime& rt;
        explicit Depth(Runtime& x) : rt(x) {
            if (++rt.eval_depth > 1'000'000 || stackTooDeep(rt, static_cast<char*>(__builtin_frame_address(0)))) {
                --rt.eval_depth;
                rt.throwError("RangeError", "too much recursion");
            }
        }
        ~Depth() { --rt.eval_depth; }
    } depth(rt_);
    FunctionData& fd = *f->code;
    FunctionInfo* info = fd.info;
    Env* const closure = fd.closure;
    rt_.env_stack.push_back(closure);   // (a root while it runs, as a call's scope is)
    struct EnvPop {
        Runtime& rt;
        ~EnvPop() { rt.env_stack.pop_back(); }
    } env_pop{rt_};
    const bool strict = info->strict;
    // The registers, on this stack: a collection mid-script finds what they hold there.
    // (Going on from machine code: they're the caller's, as it left them.) A function too
    // big for that (a bundle's one module function): on the heap, a root while it runs.
    const bool on_heap = !from && code.nregs > kStackRegs;
    std::vector<Value> heap_regs(on_heap ? code.nregs : 0);
    std::optional<TempRoots> heap_roots;
    if (on_heap) heap_roots.emplace(rt_, heap_regs);
    const uint32_t n = from ? 0 : code.nregs;
    const uint32_t on_stack = on_heap ? 0 : n;
    Value* const r = from ? from->r : on_heap ? heap_regs.data() : static_cast<Value*>(alloca(sizeof(Value) * on_stack));
    for (uint32_t i = 0; i < on_stack; ++i) new (&r[i]) Value();
    struct Regs {
        Value* r;
        uint32_t n;
        ~Regs() {
            for (uint32_t i = 0; i < n; ++i) r[i].~Value();
        }
    } regs_guard{r, on_stack};
    const size_t na = std::min<size_t>({args.size(), code.nparams, n});
    for (size_t i = 0; i < na; ++i) r[i] = args[i];

    // this: worked out the first time it's asked for. A derived class's constructor has
    // none until super() (which an arrow in it may call: then it's in the function's
    // scope, `fenv`, where the arrow sets it).
    Value this_value;
    bool this_ready = false;
    const bool derived_ctor = new_target && info->derived;
    bool this_init = !derived_ctor;
    Env* fenv = nullptr;
    const auto thisOf = [&]() -> Value {
        if (info->arrow) return thisValue(closure);   // (not kept: a super() may come yet)
        if (derived_ctor) {
            if (!(fenv ? fenv->this_initialized : this_init)) rt_.throwError("ReferenceError", "super() must be called before using this");
            return fenv ? fenv->this_value : this_value;
        }
        if (this_ready) return this_value;
        this_ready = true;
        if (strict) this_value = this_in;
        else if (this_in.isNullish() || this_in.isEmpty()) this_value = Value::object(rt_.global());
        else this_value = Value::object(rt_.toObject(this_in));
        return this_value;
    };
    if (new_target && !derived_ctor) {
        this_value = from ? from->made : Value::object(newThis(rt_, code, new_target));
        this_ready = true;
    }
    // A class's instance fields, on its new object (now, or at super() in a derived one).
    const auto initFields = [&](const Value& obj_value) {
        Object* obj = obj_value.asObject();
        for (Node* field : info->fields) {
            Env* fe = fieldEnv(f, obj_value);
            const PropertyKey key = (field->flags & kComputed) ? rt_.toPropertyKey(eval(field->a, fe, true)) : PropertyKey(field->str);
            const Value v = field->b ? eval(field->b, fe, true) : Value::undefined();
            defineField(obj, key, v);
        }
    };
    if (new_target && !derived_ctor && info->is_class_constructor && !from) initFields(this_value);
    // Its own scope, when nested functions may see into it: what they see of `this`,
    // new.target and super (as the tree-walker's function scope), and the variables they
    // may read, in their dead zone if they're let or const.
    Env* env = closure;
    if (code.needs_env) {
        env = rt_.allocate<Env>(closure);
        if (!info->arrow) {
            env->is_function = true;
            env->function = f;
            env->home = fd.home;
            env->new_target = new_target;
            if (derived_ctor) env->this_initialized = false;
            else env->this_value = thisOf();
            fenv = env;
        }
        env->vars.reserve(code.env_names.size());
        for (const VmCode::EnvName& e : code.env_names) {
            Binding b{Value::undefined(), !e.is_const, !e.lexical};
            env->vars.bind(e.name, VarMap::hashOf(e.name)) = b;
        }
        rt_.env_stack.back() = env;   // (the closure is reachable from it)
    }
    uint32_t edepth = 0;   // block scopes entered (env is that many in from the function's)
    // A scope variable: so many scopes out, at its place there.
    const auto cap = [&](uint32_t arg) -> Binding& {
        Env* e = env;
        for (uint32_t hops = arg >> 24; hops > 0; --hops) e = e->outer;
        return e->vars.entryAt(arg & 0xFFFFFF)->second;
    };
    // A name from outside, as lookup finds it; and if that was a data property of the
    // global object, with nothing in the way, where it was (cachedGlobal reads it from
    // there while no new declaration could have come in between).
    Object* const global = rt_.global();
    const bool plain_global = global->cls == ObjectClass::Ordinary || global->cls == ObjectClass::Function;
    const auto cachedGlobal = [&](uint32_t ni) -> const Value* {
        VmCode::GlobalCache& c = code.globals[code.free_nodes.of(ni)];
        if (c.gen != rt_.scope_gen || !plain_global || !global->elements.empty()) return nullptr;
        Name* nm = code.nodes[ni];
        const Property* p = global->ownAt(c.pos, nameKey(nm), nameHash(nm));
        return p && !(p->flags & kAccessor) ? &p->value : nullptr;
    };
    const auto findGlobal = [&](uint32_t ni) -> Value { return JitHelpers::findGlobal(*this, code, closure, global, plain_global, ni); };
    const auto setEnv = [&](Env* e) {
        env = e;
        rt_.env_stack.back() = e;
    };
    // An iterator record, kept in a register as an internal object: the iterator and its
    // next method and a string's characters in its slots, an array read directly in
    // `target`, the place in `cursor`, done/async/wrapped in iter_kind's bits.
    const auto packIter = [&](Object* o, const IterRec& it) {
        o->slots.resize(3);
        o->slots[0] = it.iterator;
        o->slots[1] = it.next;
        o->slots[2] = it.string;
        o->target = it.array;
        o->cursor = it.index;
        o->iter_kind = static_cast<uint8_t>((it.done ? 1 : 0) | (it.async ? 2 : 0) | (it.sync_wrapped ? 4 : 0));
    };
    const auto unpackIter = [&](const Object* o) {
        IterRec it;
        if (o->slots.size() >= 3) {   // (none: an array's, made by the machine code's helper)
            it.iterator = o->slots[0];
            it.next = o->slots[1];
            it.string = o->slots[2];
        }
        it.array = o->target;
        it.index = o->cursor;
        it.done = o->iter_kind & 1;
        it.async = o->iter_kind & 2;
        it.sync_wrapped = o->iter_kind & 4;
        return it;
    };

    const uint32_t* const ops = code.ops.data();
    Name* const* const nodes = code.nodes.data();
    const Value* const consts = code.consts.data();
    uint32_t pc = from ? from->pc : 0;
    uint32_t at = 0;   // where the instruction running now starts (for its handler)
    ThrowSite& site = throwSite();   // (this thread's: looked up once)

    // Machine code: made once the function's been hot enough; then what it has runs
    // there, and the rest here (jit.h).
    // (Read from code.jit where it's needed, not kept in a variable: the interpreter's
    // loop has no register to spare.)
    if (!code.jit_tried) warm(code, kJitCallHeat);
    // (Set up when it's first gone into: most calls never do.)
    std::optional<JitState> jst;
    // Gone into at the start (and where a throw is caught) and at a loop's back edge, the
    // code's own or this loop's: nowhere else, so the interpreter's loop tests nothing
    // for it (a test at each instruction cost calls a twentieth, a call there a tenth).
    const auto goIn = [&](uint32_t at_pc) -> uint32_t {
        const Value* known = derived_ctor ? nullptr : this_ready ? &this_value : &this_in;
        const uint32_t to = JitEntry::enter(JitEntry{this, &jst, &code, closure, global, plain_global, r, &site, prog_.get(), info, known, args}, at_pc);
        if (jst->c.thrown) [[unlikely]] {
            jst->c.thrown = false;
            at = to;   // (for its handler)
            throwAgain();
        }
        return to;
    };

    const auto nameError = [&](const Name* nm) {
        rt_.throwError("ReferenceError", "can't use '" + utf8(nm->str) + "' before it's declared");
    };
    const auto calleeName = [](const Name* call) { return call->str.empty() ? std::string("expression") : utf8(call->str); };   // (callSite)

    const auto argKey = [](uint32_t i) { return PropertyKey(utf16(std::to_string(i))); };
    const auto makeArguments = [&]() -> Object* {
        static const std::vector<PropertyKey> k_index = [] {
            std::vector<PropertyKey> out;
            for (int i = 0; i < 16; ++i) out.emplace_back(utf16(std::to_string(i)));
            return out;
        }();
        thread_local static const PropertyKey k_length(u"length"), k_callee(u"callee"), k_values(u"values"), k_caller(u"caller");
        Object* a = rt_.allocate<Object>(rt_.object_prototype, ObjectClass::Arguments);
        a->reserveProps(args.size() + 3);
        // (Made late, where parameters may have been changed since: those as they are now.)
        for (size_t i = 0; i < args.size(); ++i)
            a->defineNew(i < k_index.size() ? k_index[i] : PropertyKey(utf16(std::to_string(i))), {code.mapped && i < code.nparams ? r[i] : args[i]});
        a->defineNew(k_length, {Value::number(static_cast<double>(args.size())), nullptr, nullptr, kWritable | kConfigurable});
        a->defineNew(PropertyKey(rt_.sym_iterator), {rt_.get(Value::object(rt_.array_prototype), k_values), nullptr, nullptr, kWritable | kConfigurable});
        // callee: the function itself, in sloppy code with plain parameters (frameworks'
        // `o.extend = arguments.callee`); in strict code, %ThrowTypeError% both ways.
        if (!info->strict && info->simple_params) {
            a->defineNew(k_callee, {Value::object(f), nullptr, nullptr, kWritable | kConfigurable});
        } else if (const Property* caller = rt_.function_prototype->own(k_caller); caller && caller->getter) {
            a->defineNew(k_callee, {Value::undefined(), caller->getter, caller->getter, kAccessor});
        }
        return a;
    };

    Value result;
    bool thrown = from && from->thrown;   // (what it threw there first)
    for (bool in = !from;; in = true) {
        bool caught = false;
        Value exception;
        try {
            if (thrown) [[unlikely]] {
                thrown = false;
                at = pc;
                throwAgain();
            }
            if (in && code.jit && code.jit->has(pc)) [[unlikely]] pc = goIn(pc);   // (then that one here)
            for (;;) {
                // (All of it out of line: kept here, it cost the interpreter's loop a tenth.)
                at = pc;
                const uint32_t* o = ops + pc;
                switch (static_cast<Opc>(o[0])) {
                    case OpSite: {
                        rt_.step();
                        const Name* n = nodes[o[1]];
                        site.url = &prog_->url;
                        site.line_starts = &prog_->line_starts;
                        site.line = n->line;
                        site.offset = n->offset;
                        pc += 2;
                        break;
                    }
                    case OpUndef: r[o[1]] = Value::undefined(); pc += 2; break;
                    case OpNull: r[o[1]] = Value::null(); pc += 2; break;
                    case OpTrue: r[o[1]].setBoolean(true); pc += 2; break;
                    case OpFalse: r[o[1]].setBoolean(false); pc += 2; break;
                    case OpEmpty: r[o[1]] = Value::empty(); pc += 2; break;
                    case OpInt: r[o[1]].setNumber(static_cast<double>(o[2])); pc += 3; break;
                    case OpConst: r[o[1]] = consts[o[2]]; pc += 3; break;
                    case OpMov: r[o[1]] = r[o[2]]; pc += 3; break;
                    case OpLoadLex: {
                        if (r[o[2]].isEmpty()) nameError(nodes[o[3]]);
                        r[o[1]] = r[o[2]];
                        pc += 4;
                        break;
                    }
                    case OpCheckLex: {
                        if (r[o[1]].isEmpty()) nameError(nodes[o[2]]);
                        pc += 3;
                        break;
                    }
                    case OpThrowConst: rt_.throwError("TypeError", "assignment to constant '" + utf8(nodes[o[1]]->str) + "'"); pc += 2; break;
                    case OpLoadFree: {
                        Name* nm = nodes[o[2]];
                        if (const Value* g = cachedGlobal(o[2])) r[o[1]] = *g;
                        else if (Binding* b = cachedBinding(closure, nm); b && b->initialized) r[o[1]] = b->value;
                        else r[o[1]] = findGlobal(o[2]);
                        pc += 3;
                        break;
                    }
                    case OpLoadCallee: {
                        Name* nm = nodes[o[3]];
                        if (const Value* g = cachedGlobal(o[3])) {
                            r[o[1]] = *g;
                            r[o[2]] = Value::undefined();
                        } else if (Binding* b = cachedBinding(closure, nm); b && b->initialized) {
                            r[o[1]] = b->value;
                            r[o[2]] = Value::undefined();
                        } else {
                            Object* with = nullptr;
                            if (!findBinding(closure, nm->str, nullptr, nullptr, &with) && with) {
                                r[o[2]] = Value::object(with);
                                r[o[1]] = rt_.get(r[o[2]], PropertyKey(nm->str));
                            } else {
                                r[o[2]] = Value::undefined();
                                r[o[1]] = findGlobal(o[3]);
                            }
                        }
                        pc += 4;
                        break;
                    }
                    case OpStoreFree: {
                        Name* nm = nodes[o[1]];
                        assignName(closure, nm->str, r[o[2]], strict, nm);
                        pc += 3;
                        break;
                    }
                    case OpTypeofFree: {
                        Name* nm = nodes[o[2]];
                        Object* with = nullptr;
                        if (!findBinding(closure, nm->str, nullptr, nullptr, &with) && !with && !rt_.has(globalObject(closure), nm->str))
                            r[o[1]] = Value::string(u"undefined");
                        else
                            r[o[1]] = rt_.typeOf(lookup(closure, nm->str, nameHash(nm), nullptr, nm));
                        pc += 3;
                        break;
                    }
                    case OpDeleteFree: {
                        Name* nm = nodes[o[2]];
                        Object* with = nullptr;
                        if (findBinding(closure, nm->str, nullptr, nullptr, &with)) r[o[1]].setBoolean(false);
                        else if (with) r[o[1]].setBoolean(rt_.deleteProperty(with, nm->str));
                        else r[o[1]].setBoolean(rt_.deleteProperty(globalObject(closure), nm->str));
                        pc += 3;
                        break;
                    }
                    case OpLoadThis: r[o[1]] = thisOf(); pc += 2; break;
                    case OpGetNamed: {
                        Name* m = nodes[o[3]];
                        // An array's length and a string's first, as the machine code has them
                        // (never a property: they went through the caches, missed, and were
                        // told so, before being answered: youtube.com's 600,000 a load).
                        if ((r[o[2]].isString() || (r[o[2]].isObject() && r[o[2]].asObject()->cls == ObjectClass::Array)) && m->str.size() == 6 &&
                            m->str == u"length") {
                            r[o[1]] = Value::number(static_cast<double>(r[o[2]].isString() ? r[o[2]].stringLength() : r[o[2]].asObject()->elements.size()));
                            pc += 4;
                            break;
                        }
                        if (r[o[2]].isObject()) {
                            Object* obj = r[o[2]].asObject();
                            // A typed array's length, in a loop over it: %TypedArray%'s getter's
                            // answer (when that's what it has: none of its own).
                            thread_local static const PropertyKey k_length(u"length");
                            if (obj->cls == ObjectClass::TypedArray && rt_.typed_array_length_getter && m->str == u"length" && obj->prototype && obj->prototype->prototype) {
                                const Property* p = obj->prototype->prototype->own(k_length);
                                if (p && p->getter == rt_.typed_array_length_getter && !obj->prototype->own(k_length) && !obj->own(k_length)) {
                                    r[o[1]] = Value::number(static_cast<double>(typedLength(obj)));
                                    pc += 4;
                                    break;
                                }
                            }
                            if (o[3] < code.get_cache.size())
                                if (const Property* p = cachedGet(code.get_cache[o[3]], obj)) {
                                    if (!(p->flags & kAccessor)) r[o[1]] = p->value;
                                    else if (p->getter && p->getter == rt_.typed_array_length_getter && obj->cls == ObjectClass::TypedArray)
                                        r[o[1]] = Value::number(static_cast<double>(typedLength(obj)));
                                    else r[o[1]] = p->getter ? rt_.call(Value::object(p->getter), Value::object(obj), {}) : Value::undefined();
                                    pc += 4;
                                    break;
                                }
                            if (!m->key) m->key = std::make_unique<PropertyKey>(m->str);
                            bool absent = false;
                            if (const Property* p = lookupCached(code, o[3], obj, *m->key, absent)) {
                                if (!(p->flags & kAccessor)) r[o[1]] = p->value;
                                else if (p->getter && p->getter == rt_.typed_array_length_getter && obj->cls == ObjectClass::TypedArray)
                                    r[o[1]] = Value::number(static_cast<double>(typedLength(obj)));
                                else r[o[1]] = p->getter ? rt_.call(Value::object(p->getter), Value::object(obj), {}) : Value::undefined();
                                pc += 4;
                                break;
                            }
                            if (absent) {
                                r[o[1]] = Value::undefined();
                                pc += 4;
                                break;
                            }
                            // An array's length (never a property).
                            if (obj->cls == ObjectClass::Array && m->str == u"length") {
                                r[o[1]] = Value::number(static_cast<double>(obj->elements.size()));
                                pc += 4;
                                break;
                            }
                        }
                        // A string's method (s.charCodeAt, s.indexOf): its own are only its
                        // indexes and length, so any other name is String.prototype's, found
                        // and remembered from there as an object's would be.
                        else if (r[o[2]].isString() && rt_.string_prototype) {
                            Object* proto = rt_.string_prototype;
                            if (o[3] < code.get_cache.size())
                                if (const Property* p = cachedGet(code.get_cache[o[3]], proto)) {
                                    if (!(p->flags & kAccessor)) r[o[1]] = p->value;
                                    else r[o[1]] = p->getter ? rt_.call(Value::object(p->getter), r[o[2]], {}) : Value::undefined();
                                    pc += 4;
                                    break;
                                }
                            if (!m->key) m->key = std::make_unique<PropertyKey>(m->str);
                            bool absent = false;
                            if (const Property* p = lookupCached(code, o[3], proto, *m->key, absent)) {
                                if (!(p->flags & kAccessor)) r[o[1]] = p->value;
                                else r[o[1]] = p->getter ? rt_.call(Value::object(p->getter), r[o[2]], {}) : Value::undefined();
                                pc += 4;
                                break;
                            }
                            if (absent) {
                                r[o[1]] = Value::undefined();
                                pc += 4;
                                break;
                            }
                            if (m->str == u"length") {
                                r[o[1]] = Value::number(static_cast<double>(r[o[2]].stringLength()));
                                pc += 4;
                                break;
                            }
                        }
                        if (!m->key) m->key = std::make_unique<PropertyKey>(m->str);
                        noteLookup("get: the slow way", r[o[2]].isObject() ? r[o[2]].asObject() : nullptr, m->key.get(), &r[o[2]]);
                        r[o[1]] = rt_.get(r[o[2]], *m->key);
                        pc += 4;
                        break;
                    }
                    case OpGetElem: {
                        const Value& base = r[o[2]];
                        const Value& k = r[o[3]];
                        if (k.isNumber() && base.isObject() && base.asObject()->cls == ObjectClass::Array) {
                            const Object* a = base.asObject();
                            const double d = k.asNumber();
                            if (d >= 0 && d < static_cast<double>(a->elements.size())) {
                                const auto i = static_cast<size_t>(d);
                                if (static_cast<double>(i) == d && !a->elements[i].isEmpty()) {
                                    r[o[1]] = a->elements[i];
                                    pc += 4;
                                    break;
                                }
                            }
                        }
                        if (k.isNumber() && base.isObject() && base.asObject()->cls == ObjectClass::TypedArray) {
                            Value got;
                            if (typedGetFast(base.asObject(), k.asNumber(), got)) {
                                r[o[1]] = got;
                                pc += 4;
                                break;
                            }
                        }
                        if (Value got; stringElemFast(rt_, base, k, got)) {
                            r[o[1]] = std::move(got);
                            pc += 4;
                            break;
                        }
                        r[o[1]] = rt_.get(base, rt_.toPropertyKey(k));
                        pc += 4;
                        break;
                    }
                    case OpSetNamed: {
                        Name* m = nodes[o[2]];
                        Object* obj = r[o[1]].isObject() ? r[o[1]].asObject() : nullptr;
                        const uint32_t set_at = code.set_nodes.of(o[2]);
                        if (obj && set_at < code.set_cache.size() && (cachedSet(code.set_cache[set_at], obj, r[o[3]]) || moreSet(code, set_at, obj, r[o[3]]))) {
                            pc += 4;
                            break;
                        }
                        if (!m->key) m->key = std::make_unique<PropertyKey>(m->str);
                        JitHelpers::setSlowly(rt_, code, set_at, r[o[1]], *m->key, r[o[3]], strict);
                        pc += 4;
                        break;
                    }
                    case OpSetElem: {
                        const Value& base = r[o[1]];
                        const Value& k = r[o[2]];
                        if (k.isNumber() && base.isObject() && base.asObject()->cls == ObjectClass::Array) {
                            Object* a = base.asObject();
                            const double d = k.asNumber();
                            if (a->extensible && d >= 0 && d < static_cast<double>(a->elements.size())) {
                                const auto i = static_cast<size_t>(d);
                                if (static_cast<double>(i) == d && !a->elements[i].isEmpty()) {
                                    a->elements[i] = r[o[3]];
                                    pc += 4;
                                    break;
                                }
                            }
                            if (elementAdded(a, d, r[o[3]])) {
                                pc += 4;
                                break;
                            }
                        }
                        if (k.isNumber() && base.isObject() && base.asObject()->cls == ObjectClass::TypedArray &&
                            typedSetFast(base.asObject(), k.asNumber(), r[o[3]])) {
                            pc += 4;
                            break;
                        }
                        rt_.set(base, rt_.toPropertyKey(k), r[o[3]], strict);
                        pc += 4;
                        break;
                    }
                    case OpDeleteNamed: case OpDeleteElem: {
                        PropertyKey key;
                        if (o[0] == OpDeleteNamed) key = PropertyKey(nodes[o[3]]->str);
                        else key = rt_.toPropertyKey(r[o[3]]);
                        Object* obj = rt_.toObject(r[o[2]]);
                        const bool ok = rt_.deleteProperty(obj, key);
                        if (!ok && strict) rt_.throwError("TypeError", "can't delete property '" + shownKey(key) + "'");
                        r[o[1]].setBoolean(ok);
                        pc += 4;
                        break;
                    }
                    case OpBin:
                        if (bool is; static_cast<Op>(o[4]) == Op::InstanceOf && plainInstanceOf(rt_, r[o[2]], r[o[3]], is)) r[o[1]].setBoolean(is);
                        else r[o[1]] = binaryOp(static_cast<Op>(o[4]), r[o[2]], r[o[3]]);
                        pc += 5;
                        break;
                    case OpBAdd: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber()) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setNumber(x + y);
                        } else {
                            r[o[1]] = binaryOp(Op::Add, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBSub: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber()) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setNumber(x - y);
                        } else {
                            r[o[1]] = binaryOp(Op::Sub, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBDiv: case OpBMod: case OpBEq: case OpBNe: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber()) {
                            const double x = a.asNumber(), y = b.asNumber();
                            switch (o[0]) {
                                case OpBDiv: r[o[1]].setNumber(x / y); break;
                                case OpBMod: r[o[1]].setNumber(numberMod(x, y)); break;
                                case OpBEq: r[o[1]].setBoolean(x == y); break;
                                default: r[o[1]].setBoolean(x != y); break;
                            }
                        } else {
                            r[o[1]] = binaryOp(static_cast<Op>(o[4]), a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpIMod: {
                        const Value& a = r[o[2]];
                        const int32_t yi = static_cast<int32_t>(o[3]);
                        if (a.isNumber()) r[o[1]].setNumber(numberMod(a.asNumber(), static_cast<double>(yi)));
                        else r[o[1]] = binaryOp(Op::Mod, a, Value::number(static_cast<double>(yi)));
                        pc += 5;
                        break;
                    }
                    case OpBMul: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber()) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setNumber(x * y);
                        } else {
                            r[o[1]] = binaryOp(Op::Mul, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBLt: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber()) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setBoolean(x < y);
                        } else {
                            r[o[1]] = binaryOp(Op::Lt, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBGt: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber()) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setBoolean(x > y);
                        } else {
                            r[o[1]] = binaryOp(Op::Gt, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBLe: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber()) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setBoolean(x <= y);
                        } else {
                            r[o[1]] = binaryOp(Op::Le, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBGe: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber()) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setBoolean(x >= y);
                        } else {
                            r[o[1]] = binaryOp(Op::Ge, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBStrictEq: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber()) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setBoolean(x == y);
                        } else {
                            r[o[1]] = binaryOp(Op::StrictEq, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBStrictNe: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber()) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setBoolean(x != y);
                        } else {
                            r[o[1]] = binaryOp(Op::StrictNe, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBBitAnd: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber() && int32Exact(a.asNumber()) && int32Exact(b.asNumber())) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setNumber(static_cast<double>(toI32(x) & toI32(y)));
                        } else {
                            r[o[1]] = binaryOp(Op::BitAnd, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBBitOr: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber() && int32Exact(a.asNumber()) && int32Exact(b.asNumber())) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setNumber(static_cast<double>(toI32(x) | toI32(y)));
                        } else {
                            r[o[1]] = binaryOp(Op::BitOr, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBBitXor: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber() && int32Exact(a.asNumber()) && int32Exact(b.asNumber())) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setNumber(static_cast<double>(toI32(x) ^ toI32(y)));
                        } else {
                            r[o[1]] = binaryOp(Op::BitXor, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBShl: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber() && int32Exact(a.asNumber()) && int32Exact(b.asNumber())) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setNumber(static_cast<double>(static_cast<int32_t>(static_cast<uint32_t>(toI32(x)) << (static_cast<uint32_t>(toI32(y)) & 31))));
                        } else {
                            r[o[1]] = binaryOp(Op::Shl, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBShr: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber() && int32Exact(a.asNumber()) && int32Exact(b.asNumber())) {
                            const double x = a.asNumber(), y = b.asNumber();
                            r[o[1]].setNumber(static_cast<double>(toI32(x) >> (static_cast<uint32_t>(toI32(y)) & 31)));
                        } else {
                            r[o[1]] = binaryOp(Op::Shr, a, b);
                        }
                        pc += 5;
                        break;
                    }
                    case OpBUShr: {
                        const Value &a = r[o[2]], &b = r[o[3]];
                        if (a.isNumber() && b.isNumber() && int32Exact(a.asNumber()) && int32Exact(b.asNumber())) {
                            const uint32_t x = static_cast<uint32_t>(toI32(a.asNumber())), y = static_cast<uint32_t>(toI32(b.asNumber()));
                            r[o[1]].setNumber(static_cast<double>(x >> (y & 31)));
                        } else {
                            r[o[1]] = binaryOp(Op::UShr, a, b);
                        }
                        pc += 5;
                        break;
                    }

#define XWEB_IMM(OPC, OPER, COND, FAST)                                                  \
                    case OPC: {                                                          \
                        const Value& a = r[o[2]];                                        \
                        const int32_t yi = static_cast<int32_t>(o[3]);                   \
                        if (a.isNumber() COND) {                                         \
                            const double x = a.asNumber();                               \
                            const double y = static_cast<double>(yi);                    \
                            (void)y;                                                     \
                            FAST;                                                        \
                        } else {                                                         \
                            r[o[1]] = binaryOp(OPER, a, Value::number(static_cast<double>(yi))); \
                        }                                                                \
                        pc += 5;                                                         \
                        break;                                                           \
                    }
                    XWEB_IMM(OpIAdd, Op::Add, , r[o[1]].setNumber(x + y))
                    XWEB_IMM(OpISub, Op::Sub, , r[o[1]].setNumber(x - y))
                    XWEB_IMM(OpIBitAnd, Op::BitAnd, && int32Exact(a.asNumber()), r[o[1]].setNumber(static_cast<double>(toI32(x) & yi)))
                    XWEB_IMM(OpIBitOr, Op::BitOr, && int32Exact(a.asNumber()), r[o[1]].setNumber(static_cast<double>(toI32(x) | yi)))
                    XWEB_IMM(OpIBitXor, Op::BitXor, && int32Exact(a.asNumber()), r[o[1]].setNumber(static_cast<double>(toI32(x) ^ yi)))
                    XWEB_IMM(OpIShl, Op::Shl, && int32Exact(a.asNumber()),
                             r[o[1]].setNumber(static_cast<double>(static_cast<int32_t>(static_cast<uint32_t>(toI32(x)) << (static_cast<uint32_t>(yi) & 31)))))
                    XWEB_IMM(OpIShr, Op::Shr, && int32Exact(a.asNumber()), r[o[1]].setNumber(static_cast<double>(toI32(x) >> (static_cast<uint32_t>(yi) & 31))))
                    XWEB_IMM(OpIUShr, Op::UShr, && int32Exact(a.asNumber()),
                             r[o[1]].setNumber(static_cast<double>(static_cast<uint32_t>(toI32(x)) >> (static_cast<uint32_t>(yi) & 31))))
                    XWEB_IMM(OpILt, Op::Lt, , r[o[1]].setBoolean(x < y))
                    XWEB_IMM(OpIGt, Op::Gt, , r[o[1]].setBoolean(x > y))
                    XWEB_IMM(OpILe, Op::Le, , r[o[1]].setBoolean(x <= y))
                    XWEB_IMM(OpIGe, Op::Ge, , r[o[1]].setBoolean(x >= y))
#undef XWEB_IMM
                    // Strict equality with a number: only a number can be.
                    case OpIStrictEq: r[o[1]].setBoolean(r[o[2]].isNumber() && r[o[2]].asNumber() == static_cast<double>(static_cast<int32_t>(o[3]))); pc += 5; break;
                    case OpIStrictNe: r[o[1]].setBoolean(!(r[o[2]].isNumber() && r[o[2]].asNumber() == static_cast<double>(static_cast<int32_t>(o[3])))); pc += 5; break;

                    case OpNot: r[o[1]].setBoolean(!rt_.toBoolean(r[o[2]])); pc += 3; break;
                    case OpNeg: case OpBitNot: {
                        Value v = r[o[2]];
                        if (!v.isNumber()) v = rt_.toPrimitive(v, "number");
                        if (v.isBigInt()) {
                            const bigint::Big x = bigint::decode(v.bigintDigits());
                            r[o[1]] = Value::bigint(JSString::make(bigint::encode(o[0] == OpNeg ? bigint::negate(x) : bigint::bitNot(x))));
                        } else if (o[0] == OpNeg) {
                            r[o[1]].setNumber(-rt_.toNumber(v));
                        } else {
                            r[o[1]].setNumber(~rt_.toInt32(v));
                        }
                        pc += 3;
                        break;
                    }
                    case OpPlus: r[o[1]].setNumber(rt_.toNumber(r[o[2]])); pc += 3; break;
                    case OpTypeof: r[o[1]] = rt_.typeOf(r[o[2]]); pc += 3; break;
                    case OpTypeIs: r[o[1]].setBoolean(typeIsNamed(rt_, r[o[2]], o[3])); pc += 4; break;
                    case OpToNumeric: {
                        const Value& v = r[o[2]];
                        if (v.isNumber()) r[o[1]] = v;
                        else {
                            const Value p = rt_.toPrimitive(v, "number");
                            r[o[1]] = p.isBigInt() ? p : Value::number(rt_.toNumber(p));
                        }
                        pc += 3;
                        break;
                    }
                    case OpInc: case OpDec: {
                        const Value& v = r[o[2]];
                        const double delta = o[0] == OpInc ? 1 : -1;
                        if (v.isNumber()) {
                            r[o[1]].setNumber(v.asNumber() + delta);
                        } else {
                            const Value p = v.isBigInt() ? v : rt_.toPrimitive(v, "number");
                            if (p.isBigInt()) {
                                const bigint::Big x = bigint::decode(p.bigintDigits());
                                r[o[1]] = Value::bigint(JSString::make(bigint::encode(bigint::add(x, bigint::fromInt64(o[0] == OpInc ? 1 : -1)))));
                            } else {
                                r[o[1]].setNumber(rt_.toNumber(p) + delta);
                            }
                        }
                        pc += 3;
                        break;
                    }
                    case OpAddInPlace: {
                        Value& d = r[o[1]];
                        const Value& s = r[o[2]];
                        if (d.isNumber() && s.isNumber()) {
                            d = Value::number(d.asNumber() + s.asNumber());
                        } else if (d.isString() && s.isString() && d.stringUnshared()) {
                            std::u16string& mine = d.mutableString();
                            const std::u16string& add = s.asString();
                            if (mine.size() + add.size() > (1u << 29)) rt_.throwError("RangeError", "string too long");
                            if (&mine == &add) mine += std::u16string(add);
                            else mine += add;
                        } else {
                            d = binaryOp(Op::Add, d, s);
                        }
                        pc += 3;
                        break;
                    }
                    case OpAppendFree: {
                        // As the tree-walker's name += string: appended where the name's value
                        // is when nothing else holds it (else a quadratic copy each time).
                        Name* nm = nodes[o[2]];
                        Value& old = r[o[3]];
                        const Value& rhs = r[o[4]];
                        Env* where = nullptr;
                        Object* with = nullptr;
                        Binding* b = findBinding(closure, nm->str, &where, nullptr, &with, nameHash(nm), nm);
                        if (b && !with && b->is_mutable && b->initialized && !b->function_name && rhs.isString() && b->value.isString() &&
                            b->value.sameString(old)) {
                            old = Value();
                            if (b->value.stringUnshared()) {
                                std::u16string& mine = b->value.mutableString();
                                const std::u16string& add = rhs.asString();
                                if (mine.size() + add.size() > (1u << 29)) rt_.throwError("RangeError", "string too long");
                                if (&mine == &add) mine += std::u16string(add);
                                else mine += add;
                                r[o[1]] = b->value;
                                pc += 5;
                                break;
                            }
                            old = b->value;
                        }
                        const Value v = binaryOp(Op::Add, old, rhs);
                        assignName(closure, nm->str, v, strict, nm);
                        r[o[1]] = v;
                        pc += 5;
                        break;
                    }
                    case OpJump: pc = o[1]; break;
                    case OpJumpIfTrue: pc = rt_.toBoolean(r[o[1]]) ? o[2] : pc + 3; break;
                    case OpJumpIfFalse: pc = rt_.toBoolean(r[o[1]]) ? pc + 3 : o[2]; break;
                    case OpJumpIfNullish: pc = r[o[1]].isNullish() ? o[2] : pc + 3; break;
                    case OpJumpIfNotNullish: pc = r[o[1]].isNullish() ? pc + 3 : o[2]; break;
                    case OpJumpIfNull: pc = r[o[1]].isNull() ? o[2] : pc + 3; break;
                    case OpJumpIfNotNull: pc = r[o[1]].isNull() ? pc + 3 : o[2]; break;
                    case OpReturnUndef: result = Value::undefined(); goto done;
#define XWEB_JCMP(NAME, OPER, B, CMP, SLOW)                                               \
                    case OpJ##NAME##T: case OpJ##NAME##F: {                              \
                        const Value& a = r[o[1]];                                        \
                        const Value& bv = B;                                             \
                        bool t;                                                          \
                        if (a.isNumber() && bv.isNumber()) t = a.asNumber() CMP bv.asNumber(); \
                        else t = SLOW;                                                   \
                        pc = t == (o[0] == OpJ##NAME##T) ? o[3] : pc + 4;                \
                        break;                                                           \
                    }
                    XWEB_JCMP(RLt, Op::Lt, r[o[2]], <, rt_.toBoolean(binaryOp(Op::Lt, a, bv)))
                    XWEB_JCMP(RLe, Op::Le, r[o[2]], <=, rt_.toBoolean(binaryOp(Op::Le, a, bv)))
                    XWEB_JCMP(RGt, Op::Gt, r[o[2]], >, rt_.toBoolean(binaryOp(Op::Gt, a, bv)))
                    XWEB_JCMP(RGe, Op::Ge, r[o[2]], >=, rt_.toBoolean(binaryOp(Op::Ge, a, bv)))
#undef XWEB_JCMP
                    case OpJRStrictEqT: case OpJRStrictEqF: {
                        const Value& a = r[o[1]];
                        const Value& b = r[o[2]];
                        bool t;
                        if (a.isNumber() && b.isNumber()) t = a.asNumber() == b.asNumber();
                        else if (a.type() != b.type()) t = false;
                        else if (a.isObject()) t = a.asObject() == b.asObject();
                        else if (a.isString()) t = a.sameString(b) || a.asString() == b.asString();
                        else t = rt_.toBoolean(binaryOp(Op::StrictEq, a, b));
                        pc = t == (o[0] == OpJRStrictEqT) ? o[3] : pc + 4;
                        break;
                    }
                    case OpJIStrictEqT: case OpJIStrictEqF: {
                        const Value& a = r[o[1]];
                        const bool t = a.isNumber() && a.asNumber() == static_cast<double>(static_cast<int32_t>(o[2]));
                        pc = t == (o[0] == OpJIStrictEqT) ? o[3] : pc + 4;
                        break;
                    }
#define XWEB_JIMM(NAME, OPER, CMP)                                                       \
                    case OpJI##NAME##T: case OpJI##NAME##F: {                            \
                        const Value& a = r[o[1]];                                        \
                        const double y = static_cast<double>(static_cast<int32_t>(o[2])); \
                        bool t;                                                          \
                        if (a.isNumber()) t = a.asNumber() CMP y;                        \
                        else t = rt_.toBoolean(binaryOp(OPER, a, Value::number(y)));     \
                        pc = t == (o[0] == OpJI##NAME##T) ? o[3] : pc + 4;               \
                        break;                                                           \
                    }
                    XWEB_JIMM(Lt, Op::Lt, <)
                    XWEB_JIMM(Le, Op::Le, <=)
                    XWEB_JIMM(Gt, Op::Gt, >)
                    XWEB_JIMM(Ge, Op::Ge, >=)
#undef XWEB_JIMM

                    case OpCall: {
                        Name* call = nodes[o[6]];
                        here(call);
                        const Value& fn = r[o[2]];
                        if (fn.isObject() && charCodeAtFast(rt_, fn.asObject(), r, o)) {
                            pc += 7;
                            break;
                        }
                        // Another compiled function: straight into it.
                        if (fn.isObject()) {
                            Object* fo = fn.asObject();
                            if (fo->cls == ObjectClass::Function && fo->code && !fo->native && !fo->bound() && !fo->class_constructor && !vmProfiling()) {
                                FunctionInfo* ci = fo->code->info;
                                if (!ci->is_async && !ci->is_generator)
                                    if (VmCode* cc = vmCodeFor(ci)) {
                                        if (!code.jit_tried || code.inline_notes) [[unlikely]] considerInline(code, pc, fo, *cc, prog_.get());
                                        const std::span<const Value> av(r + o[4], o[5]);
                                        Value v;
                                        if (!(cc->pure && light(*cc, ci, nullptr) && callPure(rt_, *cc, av, v))) v = callCompiled(fo, *cc, r[o[3]], av);
                                        r[o[1]] = std::move(v);
                                        pc += 7;
                                        break;
                                    }
                            }
                        }
                        // A built-in: called straight too (the arguments are registers, on the stack).
                        if (fn.isObject()) {
                            Object* fo = fn.asObject();
                            if (fo->cls == ObjectClass::Function && fo->native && !fo->bound()) {
                                if (rt_.call_depth >= Runtime::kMaxCallDepth) rt_.throwError("RangeError", "too much recursion");
                                ++rt_.call_depth;
                                struct Down {
                                    Runtime& rt;
                                    Object* saved;
                                    ~Down() {
                                        --rt.call_depth;
                                        rt.construct_target = saved;
                                    }
                                } down{rt_, rt_.construct_target};
                                rt_.construct_target = nullptr;   // (called, not constructed)
                                const std::span<const Value> av(r + o[4], o[5]);
                                Value v;
                                if (fo->gc_safe) v = fo->native(rt_, r[o[3]], av);
                                else {
                                    Runtime::NoGc no_gc(rt_);
                                    v = fo->native(rt_, r[o[3]], av);
                                }
                                r[o[1]] = std::move(v);
                                pc += 7;
                                break;
                            }
                        }
                        if (!rt_.isCallable(fn)) rt_.throwError("TypeError", calleeName(call) + " is not a function");
                        Value v = rt_.call(fn, r[o[3]], std::span<const Value>(r + o[4], o[5]));
                        r[o[1]] = std::move(v);
                        pc += 7;
                        break;
                    }
                    case OpCallArray: {
                        Name* call = nodes[o[5]];
                        here(call);
                        const Value& fn = r[o[2]];
                        if (!rt_.isCallable(fn)) rt_.throwError("TypeError", calleeName(call) + " is not a function");
                        const Object* a = r[o[4]].asObject();
                        const std::vector<Value> list = a->elements;   // (the call may change the array)
                        Value v = rt_.call(fn, r[o[3]], list);
                        r[o[1]] = std::move(v);
                        pc += 6;
                        break;
                    }
                    case OpNew: {
                        Name* nw = nodes[o[5]];
                        here(nw);
                        const Value& fn = r[o[2]];
                        if (!rt_.isConstructor(fn)) {
                            rt_.throwError("TypeError", calleeName(nw) + " is not a constructor");
                        }
                        // A compiled constructor: straight into it, as a call is.
                        if (Object* fo = fn.asObject(); fo->cls == ObjectClass::Function && fo->code && !fo->native && !fo->bound() && !vmProfiling()) {
                            FunctionInfo* ci = fo->code->info;
                            if (!ci->is_async && !ci->is_generator)
                                if (VmCode* cc = vmCodeFor(ci)) {
                                    if ((!code.jit_tried || code.inline_notes) && !ci->derived && ci->fields.empty()) [[unlikely]] considerInline(code, pc, fo, *cc, prog_.get());
                                    Value v = callCompiled(fo, *cc, Value::undefined(), std::span<const Value>(r + o[3], o[4]), fo);
                                    if (v.isObject())
                                        cc->ctor_props = std::max<uint32_t>(cc->ctor_props, std::min<uint32_t>(static_cast<uint32_t>(v.asObject()->shapedCount()), 32));
                                    r[o[1]] = std::move(v);
                                    pc += 6;
                                    break;
                                }
                        }
                        Value v = rt_.construct(fn, std::span<const Value>(r + o[3], o[4]));
                        r[o[1]] = std::move(v);
                        pc += 6;
                        break;
                    }
                    case OpNewArray: {
                        std::vector<Value> items(r + o[2], r + o[2] + o[3]);
                        r[o[1]] = Value::object(rt_.newArray(std::move(items)));
                        pc += 4;
                        break;
                    }
                    case OpArrayNew: r[o[1]] = Value::object(rt_.newArray({})); pc += 2; break;
                    case OpArrayPush: r[o[1]].asObject()->elements.push_back(r[o[2]]); pc += 3; break;
                    case OpArrayHole: r[o[1]].asObject()->elements.push_back(Value::empty()); pc += 2; break;
                    case OpArraySpread: {
                        const std::vector<Value> items = rt_.iterateToList(r[o[2]]);
                        auto& el = r[o[1]].asObject()->elements;
                        el.insert(el.end(), items.begin(), items.end());
                        pc += 3;
                        break;
                    }
                    case OpNewObject: {
                        Object* obj = rt_.newObject();
                        obj->reserveProps(o[2]);
                        r[o[1]] = Value::object(obj);
                        pc += 3;
                        break;
                    }
                    case OpDefineNamed: {
                        Name* p = nodes[o[2]];
                        Object* obj = r[o[1]].asObject();
                        // A literal's next key: the same shape on from the same shape as the last time.
                        const uint32_t set_at = code.set_nodes.of(o[2]);
                        if (set_at < code.set_cache.size()) {
                            const VmCode::PropCache& c = code.set_cache[set_at];
                            if (c.added && obj->shape() == c.added->parent()) {
                                obj->addShaped(const_cast<Shape*>(c.added), Property{r[o[3]]});
                                pc += 4;
                                break;
                            }
                        }
                        if (!p->key) p->key = std::make_unique<PropertyKey>(p->str);
                        const Shape* before = obj->shape();
                        obj->define(*p->key, {r[o[3]]});
                        if (before && obj->shape() && obj->shape()->parent() == before && !obj->ownLater()) {
                            if (code.set_cache.size() < code.set_nodes.count) code.set_cache.resize(code.set_nodes.count);
                            code.set_cache[set_at].added = obj->shape();
                        }
                        pc += 4;
                        break;
                    }
                    case OpDefineComputed: {
                        const PropertyKey key = rt_.toPropertyKey(r[o[2]]);
                        r[o[1]].asObject()->define(key, {r[o[3]]});
                        pc += 4;
                        break;
                    }
                    case OpSetProto: {
                        const Value& v = r[o[2]];
                        Object* obj = r[o[1]].asObject();
                        if (v.isObject()) obj->prototype = v.asObject();
                        else if (v.isNull()) obj->prototype = nullptr;
                        pc += 3;
                        break;
                    }
                    case OpObjSpread: {
                        const Value src = r[o[2]];
                        if (!src.isNullish()) {
                            Object* obj = r[o[1]].asObject();
                            Object* so = rt_.toObject(src);
                            if (so->plainOwn()) {
                                obj->copyPlain(*so);
                                pc += 3;
                                break;
                            }
                            for (const PropertyKey& k : rt_.ownPropertyKeys(so)) {
                                Property prop;
                                if (!rt_.getOwnProperty(so, k, prop) || !(prop.flags & kEnumerable)) continue;
                                obj->define(k, {rt_.get(so, k, src)});
                            }
                        }
                        pc += 3;
                        break;
                    }
                    case OpTemplate: {
                        Node* t = fullNode(nodes[o[2]]);
                        std::u16string out;
                        size_t size = 0;
                        for (size_t i = 0; i < t->kids.size(); ++i) size += i % 2 == 0 ? t->kids[i]->str.size() : r[o[3] + i / 2].isString() ? r[o[3] + i / 2].asString().size() : 8;
                        out.reserve(size);
                        uint32_t sub = o[3];
                        for (size_t i = 0; i < t->kids.size(); ++i) {
                            if (i % 2 == 0) {
                                out += t->kids[i]->str;
                            } else {
                                const Value& v = r[sub++];
                                if (v.isSymbol()) rt_.throwError("TypeError", "can't convert a symbol to a string");
                                if (v.isString()) out += v.asString();
                                else out += *rt_.toString(v);
                            }
                        }
                        r[o[1]] = Value::string(std::move(out));
                        pc += 4;
                        break;
                    }
                    case OpRegex: {
                        Node* rx = fullNode(nodes[o[2]]);
                        r[o[1]] = Value::object(rt_.newRegExp(rx->str, rx->str2));
                        pc += 3;
                        break;
                    }
                    case OpNewSpread: {
                        Name* nw = nodes[o[4]];
                        here(nw);
                        const Value& fn = r[o[2]];
                        if (!rt_.isConstructor(fn)) rt_.throwError("TypeError", calleeName(nw) + " is not a constructor");
                        const std::vector<Value> list = r[o[3]].asObject()->elements;   // (as OpCallArray)
                        Value v = rt_.construct(fn, list);
                        r[o[1]] = std::move(v);
                        pc += 5;
                        break;
                    }
                    case OpImport: {
                        const std::string& from = info->program->url;
                        Value v = o[2] == kNone ? Value::object(importMeta(rt_, from)) : dynamicImport(rt_, r[o[2]], from);
                        r[o[1]] = std::move(v);
                        pc += 3;
                        break;
                    }
                    case OpTagStrings: {
                        r[o[1]] = Value::object(tagStrings(fullNode(nodes[o[2]])));
                        pc += 3;
                        break;
                    }
                    case OpThrow: throw Thrown{r[o[1]]};
                    case OpReturn: {
                        result = r[o[1]];
                        goto done;
                    }
                    case OpEndFinally: {
                        const int kind = static_cast<int>(r[o[1]].asNumber());
                        if (kind == kFinNormal) {
                            pc += 7;
                            break;
                        }
                        if (kind == kFinThrow) throw Thrown{r[o[2]]};
                        if (kind == kFinReturn) {
                            if (o[3] == kNone) {
                                result = r[o[2]];
                                goto done;
                            }
                            r[o[4]] = r[o[2]];
                            r[o[3]] = Value::number(kFinReturn);
                            for (uint32_t i = 0; i < o[6]; ++i) {
                                setEnv(env->outer);
                                --edepth;
                            }
                            pc = o[5];
                            break;
                        }
                        pc = code.stubs[static_cast<size_t>(kind - kFinJumps)];
                        break;
                    }
                    case OpForInPrep: {
                        const Value subject = r[o[2]];
                        if (Object* names = plainForIn(rt_, subject)) {
                            r[o[1]] = Value::object(names);
                            pc += 3;
                            break;
                        }
                        Object* it = rt_.allocate<Object>(nullptr, ObjectClass::Internal);
                        if (!subject.isNullish()) {
                            // Enumerable string keys, own then inherited, each name once.
                            Object* obj = rt_.toObject(subject);
                            if (obj->cls != ObjectClass::Proxy) it->target = obj;
                            std::unordered_set<std::u16string> seen;
                            WayUp up{rt_};
                            for (Object* cur = obj; cur; cur = rt_.getPrototypeOf(up.from(cur))) {
                                for (const PropertyKey& k : rt_.ownPropertyKeys(cur)) {
                                    if (k.isSymbol() || !seen.insert(k.name).second) continue;
                                    Property p;
                                    if (!rt_.getOwnProperty(cur, k, p) || !(p.flags & kEnumerable)) continue;
                                    it->elements.push_back(Value::string(k.name.str()));
                                }
                            }
                        }
                        r[o[1]] = Value::object(it);
                        pc += 3;
                        break;
                    }
                    case OpForInNext: {
                        if (forInStep(r[o[1]].asObject(), r[o[2]])) pc += 4;
                        else pc = o[3];
                        break;
                    }
                    case OpLoop:
                        rt_.safePoint();
                        if (jst) jst->f.fuel = kJitFuel;
                        if (!code.jit_tried) [[unlikely]] warm(code, 1);
                        pc += 1;
                        if (code.jit && code.jit->has(pc)) [[unlikely]] pc = goIn(pc);   // (then that one here)
                        break;
                    case OpLoadCap: {
                        const Binding& b = cap(o[2]);
                        if (!b.initialized) nameError(nodes[o[3]]);
                        r[o[1]] = b.value;
                        pc += 4;
                        break;
                    }
                    case OpStoreCap: {
                        Binding& b = cap(o[1]);
                        if (!b.initialized) nameError(nodes[o[3]]);
                        b.value = r[o[2]];
                        pc += 4;
                        break;
                    }
                    case OpInitCap: {
                        Binding& b = cap(o[1]);
                        b.value = r[o[2]];
                        b.initialized = true;
                        pc += 3;
                        break;
                    }
                    case OpAppendCap: {
                        Binding& b = cap(o[2]);
                        Value& old = r[o[3]];
                        const Value& rhs = r[o[4]];
                        if (!b.initialized) rt_.throwError("ReferenceError", "can't use a variable before it's declared");
                        if (rhs.isString() && b.value.isString() && b.value.sameString(old)) {
                            old = Value();
                            if (b.value.stringUnshared()) {
                                std::u16string& mine = b.value.mutableString();
                                const std::u16string& add = rhs.asString();
                                if (mine.size() + add.size() > (1u << 29)) rt_.throwError("RangeError", "string too long");
                                if (&mine == &add) mine += std::u16string(add);
                                else mine += add;
                                r[o[1]] = b.value;
                                pc += 5;
                                break;
                            }
                            old = b.value;
                        }
                        Value v = binaryOp(Op::Add, old, rhs);
                        Binding& again = cap(o[2]);   // (entries don't move: the same one)
                        again.value = v;
                        r[o[1]] = std::move(v);
                        pc += 5;
                        break;
                    }
                    case OpClosure: {
                        Node* fnode = fullNode(nodes[o[2]]);
                        if (fnode->kind == N::FunctionExpr && !fnode->str.empty()) {
                            // A named function expression sees its own name.
                            Env* named = rt_.allocate<Env>(env);
                            Object* fn = makeFunction(fnode->fn, named, nullptr);
                            Binding self{Value::object(fn), false, true};
                            self.function_name = true;
                            named->vars[fnode->str] = self;
                            r[o[1]] = Value::object(fn);
                        } else {
                            r[o[1]] = Value::object(makeFunction(fnode->fn, env, nullptr));
                        }
                        pc += 3;
                        break;
                    }
                    case OpClass: r[o[1]] = Value::object(classDefinition(fullNode(nodes[o[2]]), env)); pc += 3; break;
                    case OpDefineMethod: {
                        Node* p = fullNode(nodes[o[2]]);
                        Object* obj = r[o[1]].asObject();
                        const PropertyKey key = o[3] != kNone ? rt_.toPropertyKey(r[o[3]]) : PropertyKey(p->str);
                        Object* fn = makeFunction(p->fn, env, obj);
                        if (p->flags & (kGetter | kSetter)) {
                            Property* existing = obj->own(key);
                            Property prop = existing && (existing->flags & kAccessor)
                                                ? *existing
                                                : Property{Value::undefined(), nullptr, nullptr, kEnumerable | kConfigurable | kAccessor};
                            if (p->flags & kGetter) prop.getter = fn;
                            else prop.setter = fn;
                            obj->define(key, prop);
                        } else {
                            obj->define(key, {Value::object(fn)});
                        }
                        pc += 4;
                        break;
                    }
                    case OpPushEnv: {
                        Env* b = rt_.allocate<Env>(env);
                        const auto& names = code.block_envs[o[1]];
                        b->vars.reserve(names.size());
                        for (const VmCode::EnvName& e : names)
                            b->vars.bind(e.name, VarMap::hashOf(e.name)) = Binding{Value::undefined(), !e.is_const, false};
                        setEnv(b);
                        ++edepth;
                        pc += 2;
                        break;
                    }
                    case OpPopEnv: setEnv(env->outer); --edepth; pc += 1; break;
                    case OpCopyEnv: {
                        Env* c = rt_.allocate<Env>(env->outer);
                        c->vars = env->vars;
                        setEnv(c);
                        pc += 1;
                        break;
                    }
                    case OpSuperGet: case OpSuperSet: {
                        const bool get = o[0] == OpSuperGet;
                        Name* m = nodes[get ? o[2] : o[1]];
                        const uint32_t kreg = get ? o[3] : o[2];
                        Object* base;
                        if (info->arrow) base = superObject(closure);
                        else {
                            if (!fd.home) rt_.throwError("SyntaxError", "super isn't allowed here");
                            base = fd.home->prototype;
                            if (!base) rt_.throwError("TypeError", "super has no prototype here");
                        }
                        const Value self = thisOf();
                        const PropertyKey key = kreg != kNone ? rt_.toPropertyKey(r[kreg]) : PropertyKey(m->str);
                        if (get) r[o[1]] = rt_.get(base, key, self);
                        else rt_.set(base, key, r[o[3]], self);
                        pc += 4;
                        break;
                    }
                    case OpSuperCall: {
                        // The parent constructor makes this; then this class's fields go on it.
                        Env* fe = nullptr;
                        Object* ctor = f;
                        Object* nt = new_target;
                        if (info->arrow) {
                            fe = functionEnv(closure);
                            while (fe && !fe->function && fe->outer) fe = functionEnv(fe->outer);
                            if (!fe || !fe->function || !fe->function->derived) rt_.throwError("SyntaxError", "super() is only allowed in a derived class's constructor");
                            ctor = fe->function;
                            nt = fe->new_target;
                        } else {
                            if (!derived_ctor) rt_.throwError("SyntaxError", "super() is only allowed in a derived class's constructor");
                            fe = fenv;
                        }
                        if (fe ? fe->this_initialized : this_init) rt_.throwError("ReferenceError", "super() was already called");
                        Value result;
                        if (o[4] != kNone) {
                            const std::vector<Value> list = r[o[4]].asObject()->elements;
                            result = rt_.construct(Value::object(ctor->prototype), list, nt);
                        } else {
                            result = rt_.construct(Value::object(ctor->prototype), std::span<const Value>(r + o[2], o[3]), nt);
                        }
                        if (fe) {
                            fe->this_value = result;
                            fe->this_initialized = true;
                        } else {
                            this_value = result;
                            this_init = true;
                        }
                        // This class's own fields, now there's an object for them.
                        FunctionInfo* cinfo = ctor->code->info;
                        Object* obj = result.asObject();
                        for (Node* field : cinfo->fields) {
                            Env* fe2 = fieldEnv(ctor, result);
                            const PropertyKey key = (field->flags & kComputed) ? rt_.toPropertyKey(eval(field->a, fe2, true)) : PropertyKey(field->str);
                            const Value v = field->b ? eval(field->b, fe2, true) : Value::undefined();
                            defineField(obj, key, v);
                        }
                        r[o[1]] = result;
                        pc += 5;
                        break;
                    }
                    case OpYield: {
                        Value sent = generatorYield(rt_, r[o[2]]);
                        r[o[1]] = std::move(sent);
                        pc += 3;
                        break;
                    }
                    case OpYieldStar: {
                        Value got = generatorDelegate(rt_, r[o[2]]);
                        r[o[1]] = std::move(got);
                        pc += 3;
                        break;
                    }
                    case OpAwait: {
                        Value got = awaitValue(rt_, r[o[2]]);
                        r[o[1]] = std::move(got);
                        pc += 3;
                        break;
                    }
                    case OpNewTarget: {
                        if (info->arrow) {
                            Env* fe = functionEnv(closure);
                            r[o[1]] = fe && fe->new_target ? Value::object(fe->new_target) : Value::undefined();
                        } else {
                            r[o[1]] = new_target ? Value::object(new_target) : Value::undefined();
                        }
                        pc += 2;
                        break;
                    }
                    case OpRestArgs: {
                        std::vector<Value> rest;
                        for (size_t i = o[2]; i < args.size(); ++i) rest.push_back(args[i]);
                        r[o[1]] = Value::object(rt_.newArray(std::move(rest)));
                        pc += 3;
                        break;
                    }
                    case OpJumpIfNotUndef: pc = r[o[1]].isUndefined() ? pc + 3 : o[2]; break;
                    case OpCheckObjectCoercible: {
                        const Value& v = r[o[1]];
                        if (v.isNullish()) rt_.throwError("TypeError", "can't destructure " + std::string(v.isNull() ? "null" : "undefined"));
                        pc += 2;
                        break;
                    }
                    case OpTakeItems:
                        if (takeItems(r, o)) pc += 5;
                        else pc = o[4];
                        break;
                    case OpIterGet: {
                        const IterRec it = getIterator(r[o[2]], false);
                        Object* h = rt_.allocate<Object>(nullptr, ObjectClass::Internal);
                        packIter(h, it);
                        r[o[1]] = Value::object(h);
                        pc += 3;
                        break;
                    }
                    case OpIterValue: case OpIterNext: {
                        const bool value_op = o[0] == OpIterValue;
                        Object* h = r[value_op ? o[2] : o[1]].asObject();
                        IterRec it = unpackIter(h);
                        Value got;
                        bool ok;
                        try {
                            ok = iterStep(it, got);
                        } catch (...) {
                            packIter(h, it);   // (left done by a failing next())
                            throw;
                        }
                        packIter(h, it);
                        if (value_op) {
                            r[o[1]] = ok ? std::move(got) : Value::undefined();
                            pc += 3;
                        } else if (ok) {
                            r[o[2]] = std::move(got);
                            pc += 4;
                        } else {
                            pc = o[3];
                        }
                        break;
                    }
                    case OpIterRest: {
                        Object* h = r[o[2]].asObject();
                        IterRec it = unpackIter(h);
                        std::vector<Value> items;
                        {
                            TempRoots roots(rt_, items);
                            Value x;
                            try {
                                while (iterStep(it, x)) items.push_back(x);
                            } catch (...) {
                                packIter(h, it);
                                throw;
                            }
                        }
                        packIter(h, it);
                        r[o[1]] = Value::object(rt_.newArray(std::move(items)));
                        pc += 3;
                        break;
                    }
                    case OpIterClose: case OpIterCloseFin: {
                        Object* h = r[o[1]].asObject();
                        bool suppress = false;
                        if (o[0] == OpIterCloseFin) suppress = o[2] == kNone || static_cast<int>(r[o[2]].asNumber()) == kFinThrow;
                        IterRec it = unpackIter(h);
                        try {
                            iterClose(it, suppress);
                        } catch (...) {
                            packIter(h, it);
                            throw;
                        }
                        packIter(h, it);
                        pc += o[0] == OpIterClose ? 2 : 3;
                        break;
                    }
                    case OpObjRest: {
                        const Value& value = r[o[2]];
                        const Object* used = r[o[3]].asObject();
                        std::vector<PropertyKey> keys;
                        for (const Value& k : used->elements) keys.push_back(rt_.toPropertyKey(k));
                        Object* rest = rt_.newObject();
                        Object* src = rt_.toObject(value);
                        for (const PropertyKey& key : rt_.ownPropertyKeys(src)) {
                            if (std::find(keys.begin(), keys.end(), key) != keys.end()) continue;
                            Property prop;
                            if (!rt_.getOwnProperty(src, key, prop) || !(prop.flags & kEnumerable)) continue;
                            rt_.put(rest, key, rt_.get(src, key, value), kDefaultFlags);
                        }
                        r[o[1]] = Value::object(rest);
                        pc += 4;
                        break;
                    }
                    case OpArguments: r[o[1]] = Value::object(makeArguments()); pc += 2; break;
                    case OpNeedArguments:
                        if (r[o[1]].isEmpty()) r[o[1]] = Value::object(makeArguments());
                        pc += 2;
                        break;
                    case OpArgSync:
                        if (r[o[1]].isObject())
                            if (Property* p = r[o[1]].asObject()->own(argKey(o[2])); p && o[2] < args.size() && !(p->flags & kAccessor)) p->value = r[o[3]];
                        pc += 4;
                        break;
                    case OpParamSync:
                        if (r[o[1]].isObject())
                            if (const Property* p = r[o[1]].asObject()->own(argKey(o[2])); p && o[2] < args.size() && !(p->flags & kAccessor)) r[o[3]] = p->value;
                        pc += 4;
                        break;
                    case OpArgLen: {
                        if (r[o[2]].isEmpty()) r[o[1]].setNumber(static_cast<double>(args.size()));
                        else r[o[1]] = rt_.get(r[o[2]], PropertyKey(u"length"));
                        pc += 3;
                        break;
                    }
                    case OpArgElem: {
                        const Value& k = r[o[3]];
                        if (r[o[2]].isEmpty()) {
                            const double d = k.isNumber() ? k.asNumber() : -1;
                            const auto at_arg = d >= 0 && d < static_cast<double>(args.size()) ? static_cast<size_t>(d) : args.size();
                            if (at_arg < args.size() && static_cast<double>(at_arg) == d) {
                                r[o[1]] = code.mapped && at_arg < code.nparams ? Value(r[at_arg]) : args[at_arg];
                                pc += 4;
                                break;
                            }
                            r[o[2]] = Value::object(makeArguments());
                        }
                        r[o[1]] = rt_.get(r[o[2]], rt_.toPropertyKey(k));
                        pc += 4;
                        break;
                    }
                    default: rt_.throwError("InternalError", "bad bytecode");
                }
            }
        } catch (const GeneratorReturn& ret) {
            // generator.return(v) at a yield: through the finally blocks around it, then
            // returned (as a return statement there would).
            const VmCode::Handler* h = nullptr;
            for (const VmCode::Handler& c : code.handlers)
                if (c.is_finally && at >= c.start && at < c.end) {
                    h = &c;
                    break;
                }
            if (!h) throw;
            r[h->reg] = ret.value;
            r[h->kind_reg] = Value::number(kFinReturn);
            pc = h->fin_start;
            while (edepth > h->env_depth) {
                setEnv(env->outer);
                --edepth;
            }
        } catch (const Thrown& t) {
            // The innermost handler around the instruction that threw, if any.
            const VmCode::Handler* h = nullptr;
            for (const VmCode::Handler& c : code.handlers)
                if (at >= c.start && at < c.end) {
                    h = &c;
                    break;
                }
            if (!h) throw;
            exception = t.value;
            pc = h->target;
            caught = true;
            r[h->reg] = exception;
            // Out of the block scopes entered since.
            while (edepth > h->env_depth) {
                setEnv(env->outer);
                --edepth;
            }
        }
        (void)caught;
    }
done:
    if (new_target) {
        if (result.isObject()) return result;
        if (info->derived && !result.isUndefined()) rt_.throwError("TypeError", "a derived constructor may only return an object or undefined");
        if (derived_ctor) {
            if (!(fenv ? fenv->this_initialized : this_init)) rt_.throwError("ReferenceError", "a derived constructor must call super()");
            return fenv ? fenv->this_value : this_value;
        }
        return this_value;
    }
    return result;
}

}  // namespace fbx::xweb::js
