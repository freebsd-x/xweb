// A baseline JIT for the bytecode VM (vm.cc), on x86-64: a hot function's instructions
// as machine code, each where the VM's interpreter would run it.
//
// Only fast paths are machine code: numbers worked out, moves, jumps, compares, a
// statement's step, a loop's back edge. At anything else, or when a fast path's guard
// fails (a value isn't a number, a register holds a string), the code returns the
// instruction's place and the interpreter runs that one, then comes back in at the next
// instruction the code has. So the machine code never throws, never allocates, never
// calls out: errors, collection, coroutines and debugging stay the interpreter's.
//
// The registers stay where they are (the VM's on the C++ stack); nothing is kept in
// machine registers from one instruction to the next.
//
// XWEB_NO_JIT=1: none. XWEB_JIT_EAGER=1: every function on its first call (the tests).

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace fbx::xweb::js {

class Value;

namespace jit {

// What the code works on, passed in on each entry.
struct Frame {
    Value* r = nullptr;               // the registers
    uint64_t* steps = nullptr;        // the runtime's step count (Runtime::step)
    const uint64_t* budget = nullptr; // and its limit
    uint32_t site = 0xFFFFFFFFu;      // the last statement's instruction run here (OpSite), if any
    int32_t fuel = 0;                 // back edges left before one goes by the interpreter (its safe point)
    void* ctx = nullptr;              // what the helpers work with (vm.cc's)
    const void* closure = nullptr;    // the running function's scopes
    const uint64_t* places = nullptr; // Runtime::place_gen
    const void* string_proto = nullptr;            // String.prototype
    uint64_t char_code_at = 0xFFFBull << 48;       // its charCodeAt as made, a Value's bits (none: a hole's)
};

// Instructions done by a call out (vm.cc): each the interpreter's fast path alone, for an
// instruction (`o`, its words) whose values the machine code doesn't know (an array's
// element, a global, a property by the shapes, a string moved). Done: true. Not that
// case: false, having changed nothing, and the interpreter runs the instruction. They
// never throw: what a call they make threw is kept by them (vm.cc's `thrown`), and the
// false that stops the machine code there lets it go on once out of it.
struct Helpers {
    using Fn = bool (*)(void* ctx, const uint32_t* o) noexcept;
    Fn get_elem = nullptr, set_elem = nullptr, load_free = nullptr, get_named = nullptr, set_named = nullptr;
    Fn load_cap = nullptr, store_cap = nullptr, init_cap = nullptr, mov = nullptr;
    Fn store_free = nullptr, append_free = nullptr, mod = nullptr, imod = nullptr;
    Fn call = nullptr, make = nullptr, load_callee = nullptr, load_this = nullptr;
    Fn type_of = nullptr, logical_not = nullptr, text = nullptr, take_items = nullptr, obj_spread = nullptr, type_is = nullptr, instance_of = nullptr, for_in_prep = nullptr, for_in_next = nullptr, iter_get = nullptr, iter_next = nullptr;   // (text: a template)
    // Things made: a function expression's closure (in runVm's scope), an object or an
    // array literal and its parts; and the arguments' count and elements, not made.
    Fn closure = nullptr, new_object = nullptr, define_named = nullptr, new_array = nullptr;
    Fn array_new = nullptr, array_push = nullptr, array_hole = nullptr, arg_len = nullptr, arg_elem = nullptr;
    // These given the registers (rdi), not the context: pure code may use them.
    Fn strict_eq = nullptr, loose_eq = nullptr, same = nullptr;
    Fn text_order = nullptr;   // a < b and the like of two strings: else false
    Fn truthy = nullptr;   // register o[1] as a boolean, 1 or 0 (a string's, a symbol's, a BigInt's)
    Fn has = nullptr;      // `k in o` (OpBin's In) where that calls nothing: else false
    // For a place whose fast path kept saying no, so that the function stays machine code from
    // end to end: a += b where one's a string (neither an object); and a property or an
    // element read or set, a name from outside, a + b, == and != done whole, whatever they are.
    Fn add_in_place = nullptr, wholly = nullptr;
    void (*constant)(void* to, uint64_t bits) noexcept = nullptr;
    // A direct call (Direct) that stopped at pc, short of a return: gone on with by the
    // interpreter, its result written and what the call kept undone. `record`: its Frame.
    // False: it threw (kept, as a call's).
    bool (*stopped)(void* ctx, const uint32_t* o, void* record, uint32_t pc) noexcept = nullptr;
    // A direct `new`'s object, for the constructor fn with that code (its Value's bits);
    // 0: it can't be made simply (the call is the helper's then).
    uint64_t (*made)(void* ctx, void* code, const void* fn) noexcept = nullptr;
};

// A name's variable in a closure's scopes, as load_free last found it: there still while
// the closure and Runtime::place_gen are these.
struct Place {
    const void* closure = nullptr;
    const void* binding = nullptr;
    uint64_t gen = 0;
};

// Where a direct call finds and puts things: in the context (vm.cc's JitCtx), the Runtime,
// a function's code (VmCode). `known` false: none are made.
struct DirectLayout {
    bool known = false;
    int32_t record = 0, ctx = 0;             // a callee's Frame and context on the stack: their size, the context in it
    int32_t in = 0, rt = 0, code = 0, closure = 0, global = 0, plain_global = 0, r = 0, flags = 0, this_value = 0, args = 0, frame = 0, site = 0,
            calls = 0, floor = 0, global_value = 0;
    int32_t rt_depth = 0, rt_envs = 0;
    uint32_t max_depth = 0;
    int32_t code_fn = 0, code_at = 0, code_ops = 0;
};

// Where the machine code finds things (vm.cc's to say). `known` false: it doesn't look.
struct Layout {
    bool known = false;
    int32_t cls = 0, extensible = 0, elements = 0;   // in an Object (elements: its vector's begin, then its end)
    uint8_t array = 0;                               // an array's cls
    int32_t value = 0, initialized = 0;              // in a Binding
    // A function's code (in an Object: where its FunctionData is) and that's function (in
    // it: its FunctionInfo). `calls`: known.
    bool calls = false;
    int32_t fn_code = 0, code_info = 0, code_closure = 0;
    // A property read by its cache (vm.cc's PropCache), as cachedGet does it. `props`: known.
    bool props = false;
    int32_t obj_shape = 0, obj_values = 0, obj_later = 0, obj_proto = 0;   // in an Object
    int32_t obj_cursor = -1;     // an iterator's place (for-in's list of names: its elements)
    int32_t obj_target = -1, obj_iter_kind = -1;   // for-of's record: the array read directly, if any; done and the like
    int32_t obj_html_dda = -1;   // its byte saying it's document.all (false as a boolean), if known
    // A string's characters, in what its Value points to (its count of holders first): a
    // u16string's (`text`), or part of another's (`base`, if any). `strings`: known.
    bool strings = false;
    int32_t text = 0, text_base = 0, text_off = 0, text_len = 0;
    int32_t cache_shape = 0, cache_up1 = 0, cache_up2 = 0, cache_depth = 0, cache_slot = 0, cache_size = 0;
    DirectLayout direct;
};

// A call whose function has always been the same one, all machine code (VmCode::light), of
// the caller's own program (so there as long as the caller is): gone into straight from
// the caller's machine code, its registers and its Frame on the stack, while the function
// called is that one and nothing's in the way (no room, a safe point due): else the helper's.
struct Direct {
    uint32_t pc = 0;                 // the caller's OpCall, or OpNew
    const void* info = nullptr;
    const void* code = nullptr;      // its VmCode
    uint32_t nregs = 0, nparams = 0;
    bool arrow = false, strict = false;
    // The place called from, for an error's stack (a ThrowSite), and the function's name.
    const void* url = nullptr;
    const void* lines = nullptr;
    uint64_t line_offset = 0;
    const void* name = nullptr;
};
inline constexpr uint32_t kDirectRegs = 40;

// A function's property caches (vm.cc's VmCode::get_cache, sized for good: they don't move),
// read by the machine code as they are then.
struct Caches {
    const void* get = nullptr;
    size_t gets = 0;
    std::vector<uint8_t> lengths = {};             // per property read: it's of `length`
    std::vector<uint32_t> char_code_at = {};       // the OpCalls of a method so named, in order
    // Its sets' (VmCode::set_cache, sized for good too): of the nodes from set_first on.
    const void* set = nullptr;
    size_t sets = 0;
    uint32_t set_first = 0;
    std::vector<Direct> direct = {};   // its direct calls
    uint32_t nregs = 0, nparams = 0;   // its registers (0: not said); the first, its parameters
    // Where the code says which loop (its place, and 1) had other values than guessed on the
    // way in (null: none guessed), and those that did (each time compiled again for it).
    uint32_t* wrong = nullptr;
    std::vector<uint32_t> guessed_wrong = {};
    bool tries = false;                // it has a try: anything may be read where an error lands
};

// A call whose function has always been the same small one that works on its registers
// alone (VmCode::pure): its instructions done in place, in registers of its own on the
// stack, while the function called is still that one (its FunctionInfo, `info`); where
// they stop, the call is made as any other (the callee changed nothing but its registers:
// once it has set a property, nothing in it stops any more).
struct Inline {
    uint32_t pc = 0;                     // the caller's OpCall
    const void* info = nullptr;
    const std::vector<uint32_t>* ops = nullptr;
    const std::vector<uint32_t>* starts = nullptr;
    std::vector<uint64_t> consts;
    uint32_t nregs = 0, nparams = 0;
    const Place* places = nullptr;   // its names' (load_free's)
    Caches caches;
    bool arrow = false;              // (its `this` isn't the call's)
};
// The most instruction words a function done in place may have, and registers.
inline constexpr size_t kInlineWords = 96;
inline constexpr uint32_t kInlineRegs = 48;

class Code {
public:
    ~Code();
    Code(const Code&) = delete;
    Code& operator=(const Code&) = delete;

    // Where instruction pc's code is, if it has any (else the interpreter runs it).
    [[nodiscard]] bool has(uint32_t pc) const noexcept { return pc < entry_.size() && entry_[pc] >= 0; }
    // Whether pc is done here (stopping there: its fast path's guard said no).
    [[nodiscard]] bool fast(uint32_t pc) const noexcept { return pc < fast_.size() && fast_[pc]; }
    // Whether all of it is done here, but the returns (where run stops): a call needs
    // none of the interpreter unless a guard says no.
    [[nodiscard]] bool whole() const noexcept { return whole_; }
    // Whether it never calls out: what it does is in its registers alone.
    [[nodiscard]] bool pure() const noexcept { return pure_; }
    // Runs from pc (has(pc)) until an instruction the interpreter has to: its place.
    uint32_t run(Frame& f, uint32_t pc) const;
    [[nodiscard]] size_t bytes() const noexcept { return size_; }
    // For a direct call: the way in, and the first instruction's code (given to it).
    [[nodiscard]] const void* start() const noexcept { return mem_; }
    [[nodiscard]] const void* first() const noexcept { return static_cast<const char*>(mem_) + entry_[0]; }

private:
    friend std::unique_ptr<Code> compile(const std::vector<uint32_t>& ops, const std::vector<uint32_t>& starts, const std::vector<uint64_t>& consts,
                                         const Helpers& helpers, const Layout& layout, const Place* places, const std::vector<uint32_t>& avoid,
                                         const std::vector<Inline>& inlines, const Caches& caches);
    Code() = default;
    void* mem_ = nullptr;
    size_t size_ = 0;
    bool whole_ = false, pure_ = false;
    std::vector<int32_t> entry_;   // per instruction word: its code's offset, or -1
    std::vector<uint8_t> fast_;    // per instruction word: done here
};

// Machine code for a compiled function's instructions (`starts`: where each begins;
// `consts`: its constants' bits, as Values; `avoid`: instructions left to the interpreter,
// whose fast paths kept saying no; `places`: one per name, where load_free keeps them;
// `inlines`: calls done in place), or null (not on this machine, nothing worth it, no
// executable memory).
std::unique_ptr<Code> compile(const std::vector<uint32_t>& ops, const std::vector<uint32_t>& starts, const std::vector<uint64_t>& consts,
                              const Helpers& helpers, const Layout& layout, const Place* places, const std::vector<uint32_t>& avoid = {},
                              const std::vector<Inline>& inlines = {}, const Caches& caches = {});

bool enabled();
bool eager();
// XWEB_JIT_STATS=1: which instructions the code stopped at, most first, at exit.
bool stats();
void noteExit(uint32_t op);
void noteInlined();

}  // namespace jit
}  // namespace fbx::xweb::js
