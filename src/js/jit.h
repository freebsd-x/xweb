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
};

class Code {
public:
    ~Code();
    Code(const Code&) = delete;
    Code& operator=(const Code&) = delete;

    // Where instruction pc's code is, if it has any (else the interpreter runs it).
    [[nodiscard]] bool has(uint32_t pc) const noexcept { return pc < entry_.size() && entry_[pc] >= 0; }
    // Runs from pc (has(pc)) until an instruction the interpreter has to: its place.
    uint32_t run(Frame& f, uint32_t pc) const;
    [[nodiscard]] size_t bytes() const noexcept { return size_; }

private:
    friend std::unique_ptr<Code> compile(const std::vector<uint32_t>& ops, const std::vector<uint32_t>& starts, const std::vector<uint64_t>& consts);
    Code() = default;
    void* mem_ = nullptr;
    size_t size_ = 0;
    std::vector<int32_t> entry_;   // per instruction word: its code's offset, or -1
};

// Machine code for a compiled function's instructions (`starts`: where each begins;
// `consts`: its constants' bits, as Values), or null (not on this machine, nothing worth
// it, no executable memory).
std::unique_ptr<Code> compile(const std::vector<uint32_t>& ops, const std::vector<uint32_t>& starts, const std::vector<uint64_t>& consts);

bool enabled();
bool eager();
// XWEB_JIT_STATS=1: which instructions the code stopped at, most first, at exit.
bool stats();
void noteExit(uint32_t op);

}  // namespace jit
}  // namespace fbx::xweb::js
