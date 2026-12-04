#pragma once

// WebAssembly, our own: a module decoded from its binary, checked enough to run, and run
// by an interpreter over its bytes (a side table of where each block ends). The 1.0 core
// with what compilers emit today besides: sign extension, saturating truncation, bulk
// memory, multiple values, reference types' basics. Not SIMD, threads, exceptions or
// tail calls (a module using them doesn't compile). Internal to the engine; the
// JavaScript API is wasm_builtins.cc.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "xweb/js.h"

namespace fbx::xweb::js::wasm {

enum ValType : uint8_t { I32 = 0x7f, I64 = 0x7e, F32 = 0x7d, F64 = 0x7c, V128 = 0x7b, FuncRef = 0x70, ExternRef = 0x6f };
enum ExternKind : uint8_t { KFunc = 0, KTable = 1, KMemory = 2, KGlobal = 3 };

struct FuncType {
    std::vector<uint8_t> params, results;
    bool operator==(const FuncType&) const = default;
};

struct Limits {
    uint64_t min = 0;
    std::optional<uint64_t> max;
};

struct Import {
    std::string module, name;
    uint8_t kind = KFunc;
    uint32_t type = 0;              // a function's type
    uint8_t value_type = I32;       // a global's
    bool mut = false;
    uint8_t elem_type = FuncRef;    // a table's
    Limits limits;                  // a table's or memory's
};

struct Export {
    std::string name;
    uint8_t kind = KFunc;
    uint32_t index = 0;
};

// A constant expression's bytes (up to its end), worked out when instantiating.
using ConstExpr = std::vector<uint8_t>;

struct GlobalDef {
    uint8_t type = I32;
    bool mut = false;
    ConstExpr init;
};

struct TableDef {
    uint8_t elem_type = FuncRef;
    Limits limits;
};

struct ElemSegment {
    enum Mode : uint8_t { Active, Passive, Declarative } mode = Active;
    uint32_t table = 0;
    ConstExpr offset;
    std::vector<ConstExpr> items;   // each a ref.func or ref.null expression
};

struct DataSegment {
    bool active = true;
    uint32_t memory = 0;
    ConstExpr offset;
    size_t start = 0, size = 0;     // in the module's bytes
};

struct Code {
    uint32_t type = 0;
    std::vector<uint8_t> locals;    // the declared ones, one per local
    size_t start = 0, end = 0;      // its instructions, in the module's bytes
};

struct CompiledFunction;   // (wasm.cc's: a function's instructions, ready to run)

struct Module {
    std::string bytes;
    std::vector<FuncType> types;
    std::vector<Import> imports;
    std::vector<uint32_t> func_types;   // every function's, imported first
    std::vector<TableDef> tables;       // defined here
    std::vector<Limits> memories;       // defined here
    std::vector<GlobalDef> globals;     // defined here
    std::vector<Export> exports;
    std::optional<uint32_t> start;
    std::vector<ElemSegment> elems;
    std::vector<DataSegment> datas;
    std::vector<Code> codes;
    std::vector<std::pair<std::string, std::string>> custom;   // name, contents
    uint32_t imported_funcs = 0, imported_tables = 0, imported_memories = 0, imported_globals = 0;
    // The global types, imported first.
    std::vector<std::pair<uint8_t, bool>> global_types;
    std::vector<uint8_t> table_types;
    std::vector<std::shared_ptr<CompiledFunction>> compiled;   // each function's, by its index less the imported ones
};

// Decodes and checks a module; on failure, why (a CompileError's message).
std::shared_ptr<Module> compile(std::string bytes, std::string& error);

struct Instance;

// A memory: its bytes are an ArrayBuffer's (memory.buffer), grown in place.
struct Memory {
    std::shared_ptr<BufferData> data;
    std::optional<uint64_t> max;   // pages
    static constexpr uint64_t kPage = 65536;
    static constexpr uint64_t kMaxPages = 32768;   // 2 GiB
    [[nodiscard]] uint64_t pages() const { return data->bytes.size() / kPage; }
    // The old size in pages, or -1.
    int64_t grow(uint64_t delta);
};

// A reference: null, a function of an instance, or (externref) a JavaScript value kept
// in `extern_index`'s slot of whoever holds it.
struct Ref {
    Instance* instance = nullptr;   // a function's
    uint32_t func = 0;
    bool is_null = true;
    std::shared_ptr<Instance> keep;  // (the instance, as long as the table holds it)
};

struct Table {
    uint8_t elem_type = FuncRef;
    std::vector<Ref> elems;
    std::optional<uint64_t> max;
};

struct Global {
    uint8_t type = I32;
    bool mut = false;
    uint64_t value = 0;   // its bits
};

// A function imported from JavaScript: called with the arguments' bits, returns the
// results' (as many as the type says).
using HostFunction = std::function<std::vector<uint64_t>(const std::vector<uint64_t>& args)>;

struct Instance : std::enable_shared_from_this<Instance> {
    std::shared_ptr<Module> module;
    std::vector<HostFunction> host_funcs;                // the imported functions
    // An imported function that is another instance's export: called directly.
    std::vector<std::pair<std::shared_ptr<Instance>, uint32_t>> linked_funcs;
    std::vector<std::shared_ptr<Table>> tables;
    std::vector<std::shared_ptr<Memory>> memories;
    std::vector<std::shared_ptr<Global>> globals;
    std::vector<bool> dropped_elems, dropped_datas;
    Runtime* rt = nullptr;
    // Calls function `func` with `args` (their bits); a trap throws a RuntimeError.
    std::vector<uint64_t> call(uint32_t func, const std::vector<uint64_t>& args);
    // Runs a function of this module whose arguments are on the stack at `fp`; its
    // results are left there.
    void run(uint32_t func, size_t fp);
    // Runs the active segments and the start function; false with why (a LinkError's
    // message, or "!" then a RuntimeError's).
    bool initialize(std::string& error);
    // A constant expression's value.
    uint64_t evalConst(const ConstExpr& e, Ref* ref = nullptr);
    [[nodiscard]] const FuncType& typeOf(uint32_t func) const { return module->types[module->func_types[func]]; }
};

// A trap: a RuntimeError's message.
struct Trap {
    std::string message;
};

}  // namespace fbx::xweb::js::wasm
