// The WebAssembly JavaScript API over wasm.h's modules and instances: WebAssembly.Module,
// Instance, Memory, Table, Global, validate, compile, instantiate, and the errors.

#include <bit>
#include <cmath>

#include "bigint.h"
#include "internal.h"
#include "wasm.h"

namespace fbx::xweb::js {

namespace {

using Args = std::span<const Value>;
Value arg(Args a, size_t i) { return i < a.size() ? a[i] : Value::undefined(); }

// What a WebAssembly object holds, in Object::native.
struct WasmObject {
    static constexpr uint32_t kMagic = 0x5741534d;
    uint32_t magic = kMagic;
    enum Kind { ModuleK, InstanceK, MemoryK, TableK, GlobalK, FuncK } kind = ModuleK;
    std::shared_ptr<wasm::Module> module;
    std::shared_ptr<wasm::Instance> instance;
    std::shared_ptr<wasm::Memory> memory;
    std::shared_ptr<wasm::Table> table;
    std::shared_ptr<wasm::Global> global;
    uint32_t func = 0;
    // An instance's: its exported functions' objects, by index (each made once), and the
    // object that keeps what it uses alive (the Instance's own).
    std::shared_ptr<std::unordered_map<uint32_t, Object*>> funcs;
    Object* holder = nullptr;
    // A memory's: the size its current buffer was made for.
    size_t buffer_size = SIZE_MAX;
};

WasmObject* wasmOf(const Value& v, WasmObject::Kind kind) {
    if (!v.isObject() || !v.asObject()->rareIf() || !v.asObject()->rareIf()->native_state) return nullptr;
    auto* w = static_cast<WasmObject*>(v.asObject()->rare().native_state.get());
    return w->magic == WasmObject::kMagic && w->kind == kind ? w : nullptr;
}

struct Protos {
    Object *module = nullptr, *instance = nullptr, *memory = nullptr, *table = nullptr, *global = nullptr;
};
// (Per runtime: a page's, a worker's.)
thread_local std::unordered_map<Runtime*, Protos> g_protos;

Value bigValue(const bigint::Big& b) { return Value::bigint(JSString::make(bigint::encode(b))); }

int64_t toBigInt64(Runtime& rt, const Value& v) {
    const Value p = rt.toPrimitive(v, "number");
    switch (p.type()) {
        case Value::Type::BigInt: return bigint::toInt64(bigint::decode(p.bigintDigits()));
        case Value::Type::Boolean: return p.asBoolean() ? 1 : 0;
        case Value::Type::String: {
            const auto b = bigint::parse(p.asString());
            if (!b) rt.throwError("SyntaxError", "can't convert that to a BigInt");
            return bigint::toInt64(*b);
        }
        default: rt.throwError("TypeError", "can't convert that to a BigInt");
    }
}

std::string typeName(uint8_t t) {
    switch (t) {
        case wasm::I32: return "i32";
        case wasm::I64: return "i64";
        case wasm::F32: return "f32";
        case wasm::F64: return "f64";
        case wasm::FuncRef: return "anyfunc";
        case wasm::ExternRef: return "externref";
        default: return "v128";
    }
}

std::optional<uint8_t> typeFrom(const std::u16string& s) {
    if (s == u"i32") return wasm::I32;
    if (s == u"i64") return wasm::I64;
    if (s == u"f32") return wasm::F32;
    if (s == u"f64") return wasm::F64;
    if (s == u"anyfunc" || s == u"funcref") return wasm::FuncRef;
    if (s == u"externref") return wasm::ExternRef;
    return std::nullopt;
}

Object* functionObject(Runtime& rt, WasmObject& box, uint32_t func);

// A wasm value as JavaScript has it, and back.
Value fromWasm(Runtime& rt, uint64_t bits, uint8_t type, WasmObject* box = nullptr) {
    switch (type) {
        case wasm::I32: return Value::number(static_cast<int32_t>(static_cast<uint32_t>(bits)));
        case wasm::I64: return bigValue(bigint::fromInt64(static_cast<int64_t>(bits)));
        case wasm::F32: return Value::number(std::bit_cast<float>(static_cast<uint32_t>(bits)));
        case wasm::F64: return Value::number(std::bit_cast<double>(bits));
        case wasm::FuncRef:
            if (!(bits >> 32) || !box) return Value::null();
            return Value::object(functionObject(rt, *box, static_cast<uint32_t>(bits)));
        default: return Value::null();
    }
}

uint64_t toWasm(Runtime& rt, const Value& v, uint8_t type) {
    switch (type) {
        case wasm::I32: return static_cast<uint32_t>(rt.toInt32(v));
        case wasm::I64: return static_cast<uint64_t>(toBigInt64(rt, v));
        case wasm::F32: return std::bit_cast<uint32_t>(static_cast<float>(rt.toNumber(v)));
        case wasm::F64: return std::bit_cast<uint64_t>(rt.toNumber(v));
        case wasm::FuncRef:
            if (v.isNull()) return 0;
            if (auto* f = wasmOf(v, WasmObject::FuncK)) return static_cast<uint64_t>(f->func) | (1ull << 32);
            rt.throwError("TypeError", "not a WebAssembly function");
        default: return 0;   // (externref: not kept yet)
    }
}

[[noreturn]] void throwTrap(Runtime& rt, const wasm::Trap& t) { rt.throwError("RuntimeError", t.message); }

// An exported function, as a JavaScript function (made once per instance and index).
Object* functionObject(Runtime& rt, WasmObject& box, uint32_t func) {
    if (func >= box.instance->module->func_types.size()) rt.throwError("RuntimeError", "unknown function");
    if (const auto it = box.funcs->find(func); it != box.funcs->end()) return it->second;
    std::shared_ptr<wasm::Instance> inst = box.instance;
    const wasm::FuncType& type = inst->typeOf(func);
    std::shared_ptr<WasmObject> self = std::make_shared<WasmObject>();
    self->kind = WasmObject::FuncK;
    self->instance = inst;
    self->func = func;
    self->funcs = box.funcs;
    self->holder = box.holder;
    WasmObject* raw = self.get();
    Object* f = rt.newFunction(utf16(std::to_string(func)), static_cast<int>(type.params.size()),
                               [inst, func, raw](Runtime& rt, const Value&, Args a) -> Value {
        const wasm::FuncType& t = inst->typeOf(func);
        std::vector<uint64_t> args;
        args.reserve(t.params.size());
        for (size_t i = 0; i < t.params.size(); ++i) args.push_back(toWasm(rt, arg(a, i), t.params[i]));
        std::vector<uint64_t> r;
        try {
            r = inst->call(func, args);
        } catch (const wasm::Trap& trap) {
            throwTrap(rt, trap);
        }
        if (t.results.empty()) return Value::undefined();
        if (t.results.size() == 1) return fromWasm(rt, r[0], t.results[0], raw);
        std::vector<Value> out;
        for (size_t i = 0; i < t.results.size(); ++i) out.push_back(fromWasm(rt, i < r.size() ? r[i] : 0, t.results[i], raw));
        return Value::object(rt.newArray(std::move(out)));
    });
    f->rare().native_state = self;
    f->slots.push_back(Value::object(box.holder));   // what it calls stays alive with it
    (*box.funcs)[func] = f;
    box.holder->slots.push_back(Value::object(f));
    return f;
}

Object* newWith(Runtime& rt, Object* proto, std::shared_ptr<WasmObject> w) {
    Object* o = rt.newObject(proto);
    o->rare().native_state = std::move(w);
    return o;
}

Object* memoryObject(Runtime& rt, std::shared_ptr<wasm::Memory> m) {
    auto w = std::make_shared<WasmObject>();
    w->kind = WasmObject::MemoryK;
    w->memory = std::move(m);
    return newWith(rt, g_protos[&rt].memory, std::move(w));
}

Object* tableObject(Runtime& rt, std::shared_ptr<wasm::Table> t, std::shared_ptr<WasmObject> owner) {
    auto w = std::make_shared<WasmObject>();
    w->kind = WasmObject::TableK;
    w->table = std::move(t);
    if (owner) {   // (its functions' objects are its instance's)
        w->instance = owner->instance;
        w->funcs = owner->funcs;
        w->holder = owner->holder;
    }
    return newWith(rt, g_protos[&rt].table, std::move(w));
}

Object* globalObject(Runtime& rt, std::shared_ptr<wasm::Global> g) {
    auto w = std::make_shared<WasmObject>();
    w->kind = WasmObject::GlobalK;
    w->global = std::move(g);
    return newWith(rt, g_protos[&rt].global, std::move(w));
}

std::shared_ptr<wasm::Module> compileBytes(Runtime& rt, const Value& source) {
    std::string bytes;
    if (!rt.bufferBytes(source, bytes)) rt.throwError("TypeError", "WebAssembly needs a BufferSource (an ArrayBuffer or a view of one)");
    std::string why;
    auto m = wasm::compile(std::move(bytes), why);
    if (!m) rt.throwError("CompileError", "WebAssembly.Module(): " + why);
    return m;
}

Object* moduleObject(Runtime& rt, std::shared_ptr<wasm::Module> m) {
    auto w = std::make_shared<WasmObject>();
    w->kind = WasmObject::ModuleK;
    w->module = std::move(m);
    return newWith(rt, g_protos[&rt].module, std::move(w));
}

// Instantiates a module with its imports: the Instance object, or an error thrown.
Object* instantiate(Runtime& rt, const std::shared_ptr<wasm::Module>& m, const Value& imports) {
    if (!m->imports.empty() && !imports.isObject()) rt.throwError("TypeError", "WebAssembly.Instance(): imports must be an object");
    auto inst = std::make_shared<wasm::Instance>();
    inst->module = m;
    inst->rt = &rt;
    auto box = std::make_shared<WasmObject>();
    box->kind = WasmObject::InstanceK;
    box->instance = inst;
    box->funcs = std::make_shared<std::unordered_map<uint32_t, Object*>>();
    Object* holder = newWith(rt, g_protos[&rt].instance, box);
    box->holder = holder;
    const auto link = [&rt](const std::string& why) { rt.throwError("LinkError", "WebAssembly.Instance(): " + why); };

    inst->host_funcs.resize(m->imported_funcs);
    inst->linked_funcs.resize(m->imported_funcs);
    uint32_t func_at = 0;
    for (const wasm::Import& im : m->imports) {
        const Value mod = rt.get(imports, PropertyKey(utf16(im.module)));
        if (!mod.isObject()) rt.throwError("TypeError", "WebAssembly.Instance(): import module \"" + im.module + "\" isn't an object");
        const Value v = rt.get(mod, PropertyKey(utf16(im.name)));
        const std::string what = "\"" + im.module + "\" \"" + im.name + "\"";
        switch (im.kind) {
            case wasm::KFunc: {
                if (!rt.isCallable(v)) link("import " + what + " must be a function");
                holder->slots.push_back(v);
                const uint32_t index = func_at++;
                if (auto* f = wasmOf(v, WasmObject::FuncK)) {
                    if (f->instance->typeOf(f->func) != m->types[im.type]) link("imported function " + what + " has the wrong type");
                    inst->linked_funcs[index] = {f->instance, f->func};
                    break;
                }
                Runtime* r = &rt;
                const uint32_t type_index = im.type;
                const Value fn = v;
                WasmObject* raw = box.get();
                inst->host_funcs[index] = [r, fn, m, type_index, raw](const std::vector<uint64_t>& args) {
                    const wasm::FuncType& t = m->types[type_index];
                    std::vector<Value> a;
                    a.reserve(args.size());
                    for (size_t i = 0; i < t.params.size(); ++i) a.push_back(fromWasm(*r, i < args.size() ? args[i] : 0, t.params[i], raw));
                    const Value result = r->call(fn, Value::undefined(), a);
                    std::vector<uint64_t> out;
                    if (t.results.size() == 1) {
                        out.push_back(toWasm(*r, result, t.results[0]));
                    } else if (t.results.size() > 1) {
                        const std::vector<Value> list = r->iterateToList(result);
                        if (list.size() != t.results.size()) r->throwError("TypeError", "wrong number of results");
                        for (size_t i = 0; i < list.size(); ++i) out.push_back(toWasm(*r, list[i], t.results[i]));
                    }
                    return out;
                };
                break;
            }
            case wasm::KMemory: {
                auto* mem = wasmOf(v, WasmObject::MemoryK);
                if (!mem) link("import " + what + " must be a WebAssembly.Memory");
                const uint64_t pages = mem->memory->pages();
                if (pages < im.limits.min) link("memory import " + what + " is smaller than its minimum");
                if (im.limits.max && (!mem->memory->max || *mem->memory->max > *im.limits.max)) link("memory import " + what + " has a larger maximum");
                holder->slots.push_back(v);
                inst->memories.push_back(mem->memory);
                break;
            }
            case wasm::KTable: {
                auto* t = wasmOf(v, WasmObject::TableK);
                if (!t) link("import " + what + " must be a WebAssembly.Table");
                if (t->table->elems.size() < im.limits.min) link("table import " + what + " is smaller than its minimum");
                if (im.limits.max && (!t->table->max || *t->table->max > *im.limits.max)) link("table import " + what + " has a larger maximum");
                holder->slots.push_back(v);
                inst->tables.push_back(t->table);
                break;
            }
            case wasm::KGlobal: {
                if (auto* g = wasmOf(v, WasmObject::GlobalK)) {
                    if (g->global->type != im.value_type || g->global->mut != im.mut) link("global import " + what + " has the wrong type");
                    holder->slots.push_back(v);
                    inst->globals.push_back(g->global);
                    break;
                }
                if (im.mut) link("mutable global import " + what + " must be a WebAssembly.Global");
                if (im.value_type == wasm::I64 ? !v.isBigInt() : !v.isNumber()) link("global import " + what + " must be a " + (im.value_type == wasm::I64 ? "BigInt" : "Number"));
                auto g = std::make_shared<wasm::Global>();
                g->type = im.value_type;
                g->value = toWasm(rt, v, im.value_type);
                inst->globals.push_back(std::move(g));
                break;
            }
        }
    }
    for (const wasm::TableDef& t : m->tables) {
        if (t.limits.min > 10'000'000) rt.throwError("RangeError", "WebAssembly.Instance(): table too large");
        auto table = std::make_shared<wasm::Table>();
        table->elem_type = t.elem_type;
        table->elems.resize(static_cast<size_t>(t.limits.min));
        table->max = t.limits.max;
        inst->tables.push_back(std::move(table));
    }
    for (const wasm::Limits& l : m->memories) {
        if (l.min > wasm::Memory::kMaxPages) rt.throwError("RangeError", "WebAssembly.Instance(): memory too large");
        auto mem = std::make_shared<wasm::Memory>();
        mem->data = std::make_shared<BufferData>();
        try {
            mem->data->bytes.assign(static_cast<size_t>(l.min * wasm::Memory::kPage), 0);
        } catch (...) {
            rt.throwError("RangeError", "WebAssembly.Instance(): out of memory");
        }
        mem->max = l.max;
        inst->memories.push_back(std::move(mem));
    }
    for (const wasm::GlobalDef& d : m->globals) {
        auto g = std::make_shared<wasm::Global>();
        g->type = d.type;
        g->mut = d.mut;
        try {
            g->value = inst->evalConst(d.init);
        } catch (const wasm::Trap& t) {
            link(t.message);
        }
        inst->globals.push_back(std::move(g));
    }

    // Its exports, as the exports object has them.
    Object* exports = rt.newObject(nullptr);
    for (const wasm::Export& e : m->exports) {
        Value v;
        switch (e.kind) {
            case wasm::KFunc: v = Value::object(functionObject(rt, *box, e.index)); break;
            case wasm::KMemory: v = Value::object(memoryObject(rt, inst->memories[e.index])); break;
            case wasm::KTable: v = Value::object(tableObject(rt, inst->tables[e.index], box)); break;
            case wasm::KGlobal: v = Value::object(globalObject(rt, inst->globals[e.index])); break;
        }
        rt.put(exports, PropertyKey(utf16(e.name)), v, kEnumerable);
    }
    rt.preventExtensions(exports);
    rt.put(holder, u"exports", Value::object(exports), kEnumerable | kConfigurable);

    std::string why;
    if (!inst->initialize(why)) {
        if (why.starts_with("!")) rt.throwError("RuntimeError", why.substr(1));
        link(why);
    }
    return holder;
}

Object* resolved(Runtime& rt, const Value& v) {
    Object* p = rt.newPromise();
    rt.resolvePromise(p, v);
    return p;
}

// Runs `f`, giving a promise of what it returns, or rejected with what it throws.
template <class F> Value promised(Runtime& rt, F&& f) {
    Object* p = rt.newPromise();
    try {
        rt.resolvePromise(p, f());
    } catch (const Thrown& t) {
        rt.rejectPromise(p, t.value);
    }
    return Value::object(p);
}

void getter(Runtime& rt, Object* o, const char16_t* name, NativeFunction fn) {
    Object* g = rt.newFunction(std::u16string(u"get ") + name, 0, std::move(fn));
    Object* desc = rt.newObject();
    rt.put(desc, u"get", Value::object(g));
    rt.put(desc, u"configurable", Value::boolean(true));
    rt.put(desc, u"enumerable", Value::boolean(true));
    rt.defineOwnProperty(o, PropertyKey(name), Value::object(desc));
}

uint64_t indexArg(Runtime& rt, const Value& v, const char* what) {
    const double d = rt.toNumber(v);
    if (!std::isfinite(d) || d < 0 || d > 4294967295.0) rt.throwError("TypeError", std::string(what) + " must be a non-negative integer");
    return static_cast<uint64_t>(d);
}

std::optional<uint64_t> optionalIndex(Runtime& rt, const Value& desc, const char16_t* name) {
    const Value v = rt.get(desc, PropertyKey(name));
    if (v.isUndefined()) return std::nullopt;
    return indexArg(rt, v, "a descriptor's limit");
}

}  // namespace

void Runtime::installWebAssembly() {
    Runtime& rt = *this;
    Object* wa = newObject();
    put(global(), u"WebAssembly", Value::object(wa), kWritable | kConfigurable);
    put(wa, PropertyKey(sym_to_string_tag), Value::string(u"WebAssembly"), kConfigurable);

    // CompileError, LinkError, RuntimeError: Errors of their own.
    for (const char* kind : {"CompileError", "LinkError", "RuntimeError"}) {
        Object* proto = newObject(error_prototype);
        error_prototypes[kind] = proto;
        const std::string k = kind;
        Object* c = newFunction(utf16(kind), 1, [k](Runtime& rt, const Value&, Args a) -> Value {
            Object* proto = rt.error_prototypes[k];
            if (Object* nt = rt.construct_target) {
                const Value p = rt.get(Value::object(nt), u"prototype");
                if (p.isObject()) proto = p.asObject();
            }
            Object* e = rt.newObject(proto);
            e->cls = ObjectClass::Error;
            if (!arg(a, 0).isUndefined()) rt.put(e, u"message", Value::string(rt.toString(arg(a, 0))));
            return Value::object(e);
        }, true);
        put(c, u"prototype", Value::object(proto), 0);
        put(proto, u"constructor", Value::object(c));
        put(proto, u"name", Value::string(utf16(kind)));
        put(proto, u"message", Value::string(u""));
        const Value error_ctor = get(Value::object(global()), u"Error");
        if (error_ctor.isObject()) c->prototype = error_ctor.asObject();
        put(wa, PropertyKey(utf16(kind)), Value::object(c));
    }

    Protos& protos = g_protos[this];
    const auto makeClass = [&](const char16_t* name, int length, NativeFunction fn) {
        Object* proto = newObject();
        Object* c = newFunction(name, length, std::move(fn), true);
        put(c, u"prototype", Value::object(proto), 0);
        put(proto, u"constructor", Value::object(c));
        put(proto, PropertyKey(sym_to_string_tag), Value::string(std::u16string(u"WebAssembly.") + name), kConfigurable);
        put(wa, PropertyKey(name), Value::object(c));
        return std::make_pair(c, proto);
    };
    const auto needNew = [](Runtime& rt, const char* what) {
        if (!rt.construct_target) rt.throwError("TypeError", std::string("WebAssembly.") + what + " must be called with new");
    };

    // ── Module ──
    auto [module_ctor, module_proto] = makeClass(u"Module", 1, [needNew](Runtime& rt, const Value&, Args a) -> Value {
        needNew(rt, "Module");
        return Value::object(moduleObject(rt, compileBytes(rt, arg(a, 0))));
    });
    protos.module = module_proto;
    const auto moduleArg = [](Runtime& rt, const Value& v) {
        auto* w = wasmOf(v, WasmObject::ModuleK);
        if (!w) rt.throwError("TypeError", "not a WebAssembly.Module");
        return w->module;
    };
    static const char16_t* const kKinds[] = {u"function", u"table", u"memory", u"global"};
    method(module_ctor, u"exports", 1, [moduleArg](Runtime& rt, const Value&, Args a) {
        auto m = moduleArg(rt, arg(a, 0));
        std::vector<Value> out;
        for (const wasm::Export& e : m->exports) {
            Object* o = rt.newObject();
            rt.put(o, u"name", Value::string(utf16(e.name)), kWritable | kEnumerable | kConfigurable);
            rt.put(o, u"kind", Value::string(kKinds[e.kind]), kWritable | kEnumerable | kConfigurable);
            out.push_back(Value::object(o));
        }
        return Value::object(rt.newArray(std::move(out)));
    });
    method(module_ctor, u"imports", 1, [moduleArg](Runtime& rt, const Value&, Args a) {
        auto m = moduleArg(rt, arg(a, 0));
        std::vector<Value> out;
        for (const wasm::Import& im : m->imports) {
            Object* o = rt.newObject();
            rt.put(o, u"module", Value::string(utf16(im.module)), kWritable | kEnumerable | kConfigurable);
            rt.put(o, u"name", Value::string(utf16(im.name)), kWritable | kEnumerable | kConfigurable);
            rt.put(o, u"kind", Value::string(kKinds[im.kind]), kWritable | kEnumerable | kConfigurable);
            out.push_back(Value::object(o));
        }
        return Value::object(rt.newArray(std::move(out)));
    });
    method(module_ctor, u"customSections", 2, [moduleArg](Runtime& rt, const Value&, Args a) {
        auto m = moduleArg(rt, arg(a, 0));
        const std::string name = utf8(rt.toStringValue(arg(a, 1)));
        std::vector<Value> out;
        for (const auto& [n, contents] : m->custom)
            if (n == name) out.push_back(Value::object(rt.newArrayBuffer(contents)));
        return Value::object(rt.newArray(std::move(out)));
    });

    // ── Instance ──
    auto [instance_ctor, instance_proto] = makeClass(u"Instance", 1, [needNew, moduleArg](Runtime& rt, const Value&, Args a) -> Value {
        needNew(rt, "Instance");
        return Value::object(instantiate(rt, moduleArg(rt, arg(a, 0)), arg(a, 1)));
    });
    protos.instance = instance_proto;
    (void)instance_ctor;

    // ── Memory ──
    auto [memory_ctor, memory_proto] = makeClass(u"Memory", 1, [needNew](Runtime& rt, const Value&, Args a) -> Value {
        needNew(rt, "Memory");
        const Value desc = arg(a, 0);
        if (!desc.isObject()) rt.throwError("TypeError", "WebAssembly.Memory(): its argument must be an object");
        const std::optional<uint64_t> initial = optionalIndex(rt, desc, u"initial");
        const std::optional<uint64_t> maximum = optionalIndex(rt, desc, u"maximum");
        if (!initial) rt.throwError("TypeError", "WebAssembly.Memory(): initial is required");
        if (*initial > wasm::Memory::kMaxPages || (maximum && *maximum < *initial)) rt.throwError("RangeError", "WebAssembly.Memory(): bad size");
        if (rt.toBoolean(rt.get(desc, u"shared"))) rt.throwError("TypeError", "WebAssembly.Memory(): shared memory isn't supported");
        auto mem = std::make_shared<wasm::Memory>();
        mem->data = std::make_shared<BufferData>();
        mem->data->bytes.assign(static_cast<size_t>(*initial * wasm::Memory::kPage), 0);
        mem->max = maximum;
        return Value::object(memoryObject(rt, std::move(mem)));
    });
    protos.memory = memory_proto;
    (void)memory_ctor;
    const auto memoryArg = [](Runtime& rt, const Value& v) {
        auto* w = wasmOf(v, WasmObject::MemoryK);
        if (!w) rt.throwError("TypeError", "not a WebAssembly.Memory");
        return w;
    };
    // Its bytes as an ArrayBuffer: the same one until it grows (then a new one; the old
    // still sees the memory, as code that kept it expects to).
    getter(rt, memory_proto, u"buffer", [memoryArg](Runtime& rt, const Value& t, Args) {
        WasmObject* w = memoryArg(rt, t);
        Object* o = t.asObject();
        if (o->slots.empty() || w->buffer_size != w->memory->data->bytes.size()) {
            Object* b = rt.newArrayBuffer({});
            b->rare().buffer = w->memory->data;
            w->buffer_size = w->memory->data->bytes.size();
            if (o->slots.empty()) o->slots.push_back(Value::object(b));
            else o->slots[0] = Value::object(b);
        }
        return o->slots[0];
    });
    method(memory_proto, u"grow", 1, [memoryArg](Runtime& rt, const Value& t, Args a) {
        WasmObject* w = memoryArg(rt, t);
        const int64_t old = w->memory->grow(indexArg(rt, arg(a, 0), "delta"));
        if (old < 0) rt.throwError("RangeError", "WebAssembly.Memory.grow(): maximum memory size exceeded");
        return Value::number(static_cast<double>(old));
    });

    // ── Table ──
    auto [table_ctor, table_proto] = makeClass(u"Table", 1, [needNew](Runtime& rt, const Value&, Args a) -> Value {
        needNew(rt, "Table");
        const Value desc = arg(a, 0);
        if (!desc.isObject()) rt.throwError("TypeError", "WebAssembly.Table(): its argument must be an object");
        const auto type = typeFrom(rt.toStringValue(rt.get(desc, u"element")));
        if (!type || (*type != wasm::FuncRef && *type != wasm::ExternRef)) rt.throwError("TypeError", "WebAssembly.Table(): element must be 'anyfunc' or 'externref'");
        const std::optional<uint64_t> initial = optionalIndex(rt, desc, u"initial");
        const std::optional<uint64_t> maximum = optionalIndex(rt, desc, u"maximum");
        if (!initial) rt.throwError("TypeError", "WebAssembly.Table(): initial is required");
        if (*initial > 10'000'000 || (maximum && *maximum < *initial)) rt.throwError("RangeError", "WebAssembly.Table(): bad size");
        auto t = std::make_shared<wasm::Table>();
        t->elem_type = *type;
        t->elems.resize(static_cast<size_t>(*initial));
        t->max = maximum;
        return Value::object(tableObject(rt, std::move(t), nullptr));
    });
    protos.table = table_proto;
    (void)table_ctor;
    const auto tableArg = [](Runtime& rt, const Value& v) {
        auto* w = wasmOf(v, WasmObject::TableK);
        if (!w) rt.throwError("TypeError", "not a WebAssembly.Table");
        return w;
    };
    getter(rt, table_proto, u"length", [tableArg](Runtime& rt, const Value& t, Args) {
        return Value::number(static_cast<double>(tableArg(rt, t)->table->elems.size()));
    });
    method(table_proto, u"get", 1, [tableArg](Runtime& rt, const Value& t, Args a) -> Value {
        WasmObject* w = tableArg(rt, t);
        const uint64_t i = indexArg(rt, arg(a, 0), "index");
        if (i >= w->table->elems.size()) rt.throwError("RangeError", "WebAssembly.Table.get(): index out of bounds");
        const wasm::Ref& ref = w->table->elems[i];
        if (ref.is_null || !ref.instance) return Value::null();
        // Its function's object, as its instance has it.
        for (const Value& s : t.asObject()->slots)
            if (auto* f = wasmOf(s, WasmObject::FuncK); f && f->instance.get() == ref.instance && f->func == ref.func) return s;
        std::shared_ptr<wasm::Instance> inst = ref.keep ? ref.keep : ref.instance->shared_from_this();
        WasmObject box;
        box.instance = inst;
        box.funcs = w->funcs ? w->funcs : std::make_shared<std::unordered_map<uint32_t, Object*>>();
        box.holder = w->holder ? w->holder : t.asObject();
        if (inst != w->instance) {   // another instance's: its object kept here
            box.funcs = std::make_shared<std::unordered_map<uint32_t, Object*>>();
            box.holder = t.asObject();
        }
        Object* f = functionObject(rt, box, ref.func);
        return Value::object(f);
    });
    method(table_proto, u"set", 1, [tableArg](Runtime& rt, const Value& t, Args a) {
        WasmObject* w = tableArg(rt, t);
        const uint64_t i = indexArg(rt, arg(a, 0), "index");
        if (i >= w->table->elems.size()) rt.throwError("RangeError", "WebAssembly.Table.set(): index out of bounds");
        const Value v = arg(a, 1);
        if (v.isNullish()) {
            w->table->elems[i] = wasm::Ref{};
        } else if (auto* f = wasmOf(v, WasmObject::FuncK)) {
            w->table->elems[i] = wasm::Ref{f->instance.get(), f->func, false, f->instance};
            t.asObject()->slots.push_back(v);
        } else {
            rt.throwError("TypeError", "WebAssembly.Table.set(): not a WebAssembly function");
        }
        return Value::undefined();
    });
    method(table_proto, u"grow", 1, [tableArg](Runtime& rt, const Value& t, Args a) {
        WasmObject* w = tableArg(rt, t);
        const uint64_t n = indexArg(rt, arg(a, 0), "delta");
        const uint64_t old = w->table->elems.size();
        if (old + n > w->table->max.value_or(10'000'000) || old + n > 10'000'000) rt.throwError("RangeError", "WebAssembly.Table.grow(): failed to grow");
        w->table->elems.resize(static_cast<size_t>(old + n));
        return Value::number(static_cast<double>(old));
    });

    // ── Global ──
    auto [global_ctor, global_proto] = makeClass(u"Global", 1, [needNew](Runtime& rt, const Value&, Args a) -> Value {
        needNew(rt, "Global");
        const Value desc = arg(a, 0);
        if (!desc.isObject()) rt.throwError("TypeError", "WebAssembly.Global(): its argument must be an object");
        const auto type = typeFrom(rt.toStringValue(rt.get(desc, u"value")));
        if (!type || *type == wasm::FuncRef || *type == wasm::ExternRef) rt.throwError("TypeError", "WebAssembly.Global(): value must be i32, i64, f32 or f64");
        auto g = std::make_shared<wasm::Global>();
        g->type = *type;
        g->mut = rt.toBoolean(rt.get(desc, u"mutable"));
        if (!arg(a, 1).isUndefined()) g->value = toWasm(rt, arg(a, 1), *type);
        return Value::object(globalObject(rt, std::move(g)));
    });
    protos.global = global_proto;
    (void)global_ctor;
    const auto globalArg = [](Runtime& rt, const Value& v) {
        auto* w = wasmOf(v, WasmObject::GlobalK);
        if (!w) rt.throwError("TypeError", "not a WebAssembly.Global");
        return w;
    };
    {
        Object* g = newFunction(u"get value", 0, [globalArg](Runtime& rt, const Value& t, Args) {
            WasmObject* w = globalArg(rt, t);
            return fromWasm(rt, w->global->value, w->global->type);
        });
        Object* s = newFunction(u"set value", 1, [globalArg](Runtime& rt, const Value& t, Args a) {
            WasmObject* w = globalArg(rt, t);
            if (!w->global->mut) rt.throwError("TypeError", "WebAssembly.Global: can't set an immutable global");
            w->global->value = toWasm(rt, arg(a, 0), w->global->type);
            return Value::undefined();
        });
        Object* desc = newObject();
        put(desc, u"get", Value::object(g));
        put(desc, u"set", Value::object(s));
        put(desc, u"configurable", Value::boolean(true));
        put(desc, u"enumerable", Value::boolean(true));
        defineOwnProperty(global_proto, PropertyKey(u"value"), Value::object(desc));
        method(global_proto, u"valueOf", 0, [globalArg](Runtime& rt, const Value& t, Args) {
            WasmObject* w = globalArg(rt, t);
            return fromWasm(rt, w->global->value, w->global->type);
        });
    }

    // ── The functions ──
    method(wa, u"validate", 1, [](Runtime& rt, const Value&, Args a) {
        std::string bytes;
        if (!rt.bufferBytes(arg(a, 0), bytes)) rt.throwError("TypeError", "WebAssembly.validate(): needs a BufferSource");
        std::string why;
        return Value::boolean(wasm::compile(std::move(bytes), why) != nullptr);
    });
    method(wa, u"compile", 1, [](Runtime& rt, const Value&, Args a) {
        const Value source = arg(a, 0);
        return promised(rt, [&] { return Value::object(moduleObject(rt, compileBytes(rt, source))); });
    });
    method(wa, u"instantiate", 1, [](Runtime& rt, const Value&, Args a) {
        const Value source = arg(a, 0), imports = arg(a, 1);
        if (auto* w = wasmOf(source, WasmObject::ModuleK)) {
            auto m = w->module;
            return promised(rt, [&] { return Value::object(instantiate(rt, m, imports)); });
        }
        return promised(rt, [&] {
            auto m = compileBytes(rt, source);
            Object* inst = instantiate(rt, m, imports);
            Object* out = rt.newObject();
            rt.put(out, u"module", Value::object(moduleObject(rt, m)), kWritable | kEnumerable | kConfigurable);
            rt.put(out, u"instance", Value::object(inst), kWritable | kEnumerable | kConfigurable);
            return Value::object(out);
        });
    });
    (void)resolved;
}

}  // namespace fbx::xweb::js
