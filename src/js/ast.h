#pragma once

// The parser's tree, and the lexer's tokens. Internal to the engine.

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "xweb/js.h"

namespace fbx::xweb::js {

enum class Tok : uint8_t {
    Eof, Identifier, Keyword, Number, String, Template, Regex, Punct, PrivateName,
};

struct Token {
    Tok type = Tok::Eof;
    std::u16string value;     // identifier name, keyword, punctuator, cooked string
    std::u16string raw;       // a template part's raw text; a regex's flags
    double number = 0;
    bool newline_before = false;
    bool escaped = false;     // an identifier written with \u escapes (can't be a keyword)
    bool template_tail = false;   // a template part ending the literal
    bool cooked_ok = true;    // a template part with a valid escape everywhere
    bool legacy_octal = false;   // 0777: not in strict code
    bool bigint = false;         // 123n: `value` holds its digits
    uint32_t line = 1;
    uint32_t begin = 0, end = 0;
};

enum class N : uint8_t {
    // Statements
    Program, VarDecl, Declarator, FunctionDecl, ClassDecl, Return, If, For, ForIn, ForOf, While, DoWhile,
    Block, ExprStmt, Empty, Break, Continue, Throw, Try, Switch, Case, Labeled, Debugger, With,
    // Expressions
    Number, String, Template, TaggedTemplate, Regex, Identifier, This, Super, Array, Object, Property,
    FunctionExpr, Arrow, ClassExpr, Method, Unary, Update, Binary, Logical, Assign, Conditional, Call, New,
    Member, Sequence, Spread, NewTarget, Hole, Boolean, Null, Undefined, OptionalChain, Yield, Await,
    ImportCall, ImportMeta, BigInt,
    // Modules
    ImportDecl, ExportDecl, ImportSpec, ExportSpec,
    // Patterns
    ArrayPattern, ObjectPattern, PatternProperty, AssignPattern, Rest,
};

// Operators, as their own small numbers.
enum class Op : uint8_t {
    None,
    // Binary
    Add, Sub, Mul, Div, Mod, Exp, Shl, Shr, UShr, BitAnd, BitOr, BitXor,
    Eq, Ne, StrictEq, StrictNe, Lt, Gt, Le, Ge, In, InstanceOf,
    // Logical
    And, Or, Nullish,
    // Unary
    Neg, Plus, Not, BitNot, TypeOf, Void, Delete,
    // Update
    Inc, Dec,
};

struct FunctionInfo;
struct VmCode;   // a function compiled for the bytecode VM (vm.cc)

// A string most nodes don't have (a template part's raw text, a regex's flags, an
// import's local name): held out of line, so a node is 16 bytes smaller (a page's
// scripts are millions of nodes). Reads as a std::u16string, empty when there's none.
class RareString {
public:
    RareString() = default;
    RareString(const RareString& o) : s_(o.s_ ? std::make_unique<std::u16string>(*o.s_) : nullptr) {}
    RareString& operator=(const RareString& o) {
        s_ = o.s_ ? std::make_unique<std::u16string>(*o.s_) : nullptr;
        return *this;
    }
    RareString(RareString&&) noexcept = default;
    RareString& operator=(RareString&&) noexcept = default;
    RareString& operator=(std::u16string v) {
        if (v.empty()) s_.reset();
        else s_ = std::make_unique<std::u16string>(std::move(v));
        return *this;
    }
    [[nodiscard]] const std::u16string& get() const noexcept {
        static const std::u16string kEmpty;
        return s_ ? *s_ : kEmpty;
    }
    operator const std::u16string&() const noexcept { return get(); }
    [[nodiscard]] bool empty() const noexcept { return !s_ || s_->empty(); }
    friend bool operator==(const RareString& a, const std::u16string& b) { return a.get() == b; }
    friend bool operator==(const std::u16string& a, const RareString& b) { return a == b.get(); }
    friend bool operator!=(const RareString& a, const std::u16string& b) { return a.get() != b; }
    friend bool operator!=(const std::u16string& a, const RareString& b) { return a != b.get(); }

private:
    std::unique_ptr<std::u16string> s_;
};

inline constexpr uint32_t kGlobalSlot = 0xFFFFFFFFu;
// kGlobalPos + n: in none, the global object's property made n-th (as last found there).
inline constexpr uint32_t kGlobalPos = 0x80000000u;

// What's asked of most nodes once their function is compiled: a name, a place in the
// source. Compiled code keeps this much of them (KeepWhatRuns in vm.cc).
struct Name {
    explicit Name(N k) noexcept : kind(k) {}
    N kind;
    Op op = Op::None;
    uint32_t line = 0;
    uint32_t flags = 0;
    uint32_t offset = 0;          // where in its source it starts (a column, with Program::line_starts)
    std::u16string str;           // a name, a string's value; a compiled call's: what it calls, for errors
    // A member access's key (a.b's "b"), made once: each access used to copy the name.
    std::unique_ptr<PropertyKey> key;
    // A number literal's value, or an identifier's name hash for scope lookups (0 until
    // it's asked): no node is both, and these are millions of nodes.
    union {
        double number = 0;
        size_t name_hash;
    };
    // Where an identifier was found last: this many scopes out, at this slot there (or
    // kGlobalSlot: in none, so the global object's). -1 not yet, -2 never (a with).
    int32_t scope_hops = -1;
    uint32_t scope_slot = 0;
};

struct Node : Name {
    explicit Node(N k) noexcept : Name(k) {}
    RareString str2;              // a template's raw text, a regex's flags, an import's local name
    Node* a = nullptr;
    Node* b = nullptr;
    Node* c = nullptr;
    Node* d = nullptr;
    std::vector<Node*> kids;
    FunctionInfo* fn = nullptr;   // functions, arrows, methods, classes' constructors
    const std::vector<std::u16string>* lexical = nullptr;   // a block's let/const/class names (its Program keeps them)
    std::unique_ptr<JSString> literal;   // a string literal's value, shared by each evaluation
};

// Node flags.
enum : uint32_t {
    kLet = 1, kConst = 2, kVar = 4,           // VarDecl, ForIn/ForOf left side
    kComputed = 8, kOptional = 16,            // Member, Property, Call
    kPrefix = 32,                             // Update
    kStatic = 64, kGetter = 128, kSetter = 256, kShorthand = 512, kMethodProp = 1024, kSpreadProp = 2048,
    kParenthesized = 4096,
    kField = 8192,                            // a class field
    kAwait = 16384,                           // for await (… of …)
    kDefault = 32768,                         // export default
    kNamespace = 65536,                       // import * as ns, export * as ns
    kHoisted = 131072,                        // export default function () {}: made at link time
    kStaticBlock = 262144,                    // a class's static { ... } (with kStatic | kField)
    kCaptureKnown = 1u << 19, kCaptures = 1u << 20,   // For: whether its parts make functions or eval
    kTagged = 1u << 21,                       // a Template with a tag before it: its raw texts are wanted
};

// Where nodes are made: never moved, and let go all at once (or the last ones made, when
// what they were read as turns out to be something else). A function's body has one of its
// own, so that it can go when the function has been compiled (keepWhatRuns in vm.cc).
class NodeArena {
public:
    NodeArena() = default;
    explicit NodeArena(size_t nodes) : first_(nodes) {}   // room for so many, known beforehand
    ~NodeArena() { popTo(0); }
    NodeArena(const NodeArena&) = delete;
    NodeArena& operator=(const NodeArena&) = delete;
    Node* make(N kind) {
        if (chunks_.empty() || used_ == capacity(chunks_.size() - 1)) {
            chunks_.push_back(nullptr);   // (first: it may throw)
            chunks_.back() = static_cast<Node*>(::operator new(capacity(chunks_.size() - 1) * sizeof(Node)));
            used_ = 0;
        }
        Node* n = new (chunks_.back() + used_) Node(kind);
        ++used_;
        ++size_;
        return n;
    }
    [[nodiscard]] size_t size() const noexcept { return size_; }
    void popTo(size_t n) {
        while (size_ > n) {
            chunks_.back()[--used_].~Node();
            --size_;
            if (used_ == 0) {
                ::operator delete(chunks_.back());
                chunks_.pop_back();
                used_ = chunks_.empty() ? 0 : capacity(chunks_.size() - 1);
            }
        }
    }
    // Where its nodes are, from and to, in the order of their addresses.
    [[nodiscard]] std::vector<std::pair<const Node*, const Node*>> places() const {
        std::vector<std::pair<const Node*, const Node*>> all;
        all.reserve(chunks_.size());
        for (size_t i = 0; i < chunks_.size(); ++i) all.emplace_back(chunks_[i], chunks_[i] + capacity(i));
        std::sort(all.begin(), all.end(), [](const auto& x, const auto& y) { return std::less<const Node*>()(x.first, y.first); });
        return all;
    }
    std::vector<std::shared_ptr<const std::vector<std::u16string>>> lexicals;   // what its nodes' `lexical` point to

private:
    [[nodiscard]] size_t capacity(size_t chunk) const noexcept { return chunk == 0 ? first_ : size_t{4} << (chunk < 6 ? chunk : 6); }
    std::vector<Node*> chunks_;
    size_t used_ = 0;   // of the last chunk
    size_t size_ = 0;
    size_t first_ = 4;
};

// Names used in a function and those inside it (parts of its Program's text, or its
// kept_names: they outlive the nodes), and whether
// there's a direct eval there.
struct FunctionNames {
    std::vector<std::u16string_view> names;
    bool eval = false;
};

struct Program;
// A function whose body was read (its errors are known) and let go again: most of a page's
// functions are never called, and their trees were a third of its memory. Where the body
// starts and what it's inside, to read it again at the first call (ensureBody).
struct LazyBody {
    Program* program = nullptr;
    uint32_t pos = 0, line = 0;   // its "{"
    bool new_target = false, super_property = false, super_call = false, no_in = false;
};

// What reading a let-go body found, kept while a function around it is let go too: read
// again for a call, that one passes over this body to its end instead of reading it (and
// each inside it) once more. By its "{"'s place, in Program::passed. (Or read by a helper,
// before anyone came to it: readAlongside.)
struct PassedBody {
    uint32_t end = 0, end_line = 0;   // its "}"
    uint32_t line = 0;                // its "{"'s, counted from where end_line is
    uint32_t start = 0;               // where its function starts (an arrow's: UINT32_MAX)
    bool is_async = false, is_generator = false;   // its function: what it was read as
    int deep = 0;                     // how deep its nesting went
    bool new_target = false, super_property = false, super_call = false, no_in = false, was_strict = false;   // where it was
    bool strict = false, uses_arguments = false, own_arguments = false, uses_this = false, scope_escapes = false;
    std::shared_ptr<const FunctionNames> names;
};

struct FunctionInfo {
    std::u16string name;
    // A class's constructor's, if there's an eval in the class: its private names and their
    // keys, for what's evaluated there.
    std::vector<std::pair<std::u16string, std::u16string>> eval_privates;
    std::vector<Node*> params;        // patterns
    Node* body = nullptr;             // a Block, or an arrow's expression; null while `lazy`
    std::unique_ptr<LazyBody> lazy;
    std::unique_ptr<NodeArena> own;   // its body's nodes (null: an arrow's expression, with those around it)
    Program* program = nullptr;       // what it's in
    bool arrow = false;
    bool expression_body = false;
    bool strict = false;
    bool uses_arguments = false;      // reads `arguments`
    bool own_arguments = false;       // reads `name.arguments`, its own name's: the legacy
                                      // function.arguments, this call's while it runs
    bool uses_this = false;
    // Makes a function (or class, or method) or names `eval`: something may hold on
    // to its scope after the call. Without it, the call's scopes die with the call.
    bool scope_escapes = false;
    bool is_method = false;
    bool is_class_constructor = false;
    bool is_async = false;
    bool is_generator = false;
    bool derived = false;
    bool simple_params = true;
    int length = 0;                   // parameters before the first default or rest
    std::vector<std::u16string> var_names;   // `var` and parameter-free hoisting
    std::vector<size_t> var_hashes;          // their hashes, worked out at the first call
    std::vector<Node*> function_decls;       // hoisted with their values
    std::vector<Node*> fields;               // a class constructor's instance fields
    std::u16string_view source;              // its text (Program::text's), for toString
    // Its bytecode, once compiled (vm.cc): vm_state 0 not tried yet, 1 compiled, 2 not
    // something the VM runs (the tree-walker does).
    std::shared_ptr<VmCode> vm;
    uint8_t vm_state = 0;
    std::shared_ptr<const FunctionNames> names;   // (vm.cc's, once a function it's in is compiled)
    JSString name_value;   // `name` as a string value, made once (each function made from it shares it)
};

// Where the statement running now is: its script's URL and line, for an error's stack.
// (One runtime runs at a time on a thread; a Program forgets itself here as it goes.)
struct ThrowSite {
    const std::string* url = nullptr;
    const std::vector<uint32_t>* line_starts = nullptr;
    uint32_t line = 0;
    uint32_t offset = 0;
};
inline thread_local ThrowSite t_throw_site;
inline ThrowSite& throwSite() noexcept { return t_throw_site; }
// The script functions being called, innermost last: each with where it was called from,
// for an error's stack (as V8 writes it, which pages and their tools read).
struct CallFrame {
    ThrowSite site;                   // the call, in its caller
    const std::u16string* name;       // the function called
};
// (Reached through a pointer: a thread_local of a type with a constructor costs a call to
// its initialization check at every use, and every call uses it twice.)
inline thread_local std::vector<CallFrame>* t_call_frames_p = nullptr;
inline std::vector<CallFrame>& callFrames() noexcept {
    std::vector<CallFrame>* v = t_call_frames_p;
    if (!v) [[unlikely]] v = t_call_frames_p = new std::vector<CallFrame>();   // (kept for the thread's life)
    return *v;
}
// "\n    at url:line:1" for where that is, or nothing: what an error's stack ends with.
std::u16string stackLine();

struct Program {
    Program() = default;
    Program(const Program&) = delete;
    Program& operator=(const Program&) = delete;
    ~Program() {
        if (throwSite().url == &url) {
            throwSite().url = nullptr;
            throwSite().line_starts = nullptr;
        }
    }
    std::u16string_view text;        // its source, which its functions' texts are parts of
    std::u16string own_text;         // (kept here; a helper's is the program's it reads for)
    std::string url;                 // a module's (or a script's) URL, for import() and import.meta
    std::vector<uint32_t> line_starts;   // the offset each line starts at, for columns
    uint32_t make_offset = 0;        // set by the parser: where the token being read starts
    bool module = false;
    NodeArena nodes;                 // those outside any function's body
    NodeArena* making = &nodes;      // where the parser is making them now
    std::deque<FunctionInfo> functions;
    std::unordered_set<std::u16string> kept_names;   // FunctionInfo::names' that aren't as `text` has them
    std::unordered_map<uint32_t, PassedBody> passed;
    Node* root = nullptr;
    FunctionInfo* top = nullptr;   // the script itself, as a function: its hoisting
    Node* make(N kind, uint32_t line) {
        Node* n = making->make(kind);
        n->line = line;
        n->offset = make_offset;
        return n;
    }
};

class Lexer {
public:
    explicit Lexer(std::u16string_view src) : s_(src) {}
    Token next(bool regex_allowed);
    // A template literal's next part, after the `}` that ended a substitution.
    Token templatePart();
    [[nodiscard]] uint32_t line() const noexcept { return line_; }
    [[nodiscard]] size_t pos() const noexcept { return i_; }
    void reset(size_t pos, uint32_t line) { i_ = pos; line_ = line; }
    // The next character that isn't a space or a line's end (0: none left).
    [[nodiscard]] char16_t nextChar() const;
    std::string error;
    bool module = false;   // module code: no HTML-like comments

private:
    bool skipSpace(bool& newline);
    Token identifier(Token t);
    Token numberLiteral(Token t);
    Token stringLiteral(Token t, char16_t quote);
    Token templateLiteral(Token t);
    Token regexLiteral(Token t);
    bool escape(std::u16string& out, bool in_template, bool& ok);
    std::u16string_view s_;
    size_t i_ = 0;
    uint32_t line_ = 1;
};

// Parses a script. On a syntax error, `error` says what and where, and the result is null.
// Where eval code sits: inside a function, a method, a derived class's constructor.
struct EvalContext {
    bool new_target = false;
    bool super_property = false;
    bool super_call = false;
    std::vector<std::pair<std::u16string, std::u16string>> privates;   // the classes' around it, inner first: #x, its key
};
// Works out what compiling its functions will ask of them (FunctionInfo::names).
void surveyNames(Program& prog);
// The same for one function, whose nodes are about to go: the names kept by its program.
// False if it can't be done.
bool surveyFunction(Program& prog, FunctionInfo* fn);
// Compiles a program's longer functions that will be called as soon as it runs, before it
// does: on the thread that read it, while nobody else has it.
void compileAhead(Program& prog);
// Reads a let-go body again: before anything looks at `body` or `function_decls`.
void readBody(FunctionInfo* fn);
inline void ensureBody(FunctionInfo* fn) {
    if (fn->lazy) [[unlikely]] readBody(fn);
}
// What parseAhead made of it, if it did: nobody else's from then on.
std::unique_ptr<Program> takeParsed(std::string_view source, bool module);
std::unique_ptr<Program> parse(std::u16string_view source, std::string& error, bool strict = false, bool module = false,
                               const EvalContext* eval = nullptr, unsigned helpers = 0);   // (threads of its own besides, for a long one)

[[nodiscard]] bool isIdStart(char32_t c);
[[nodiscard]] bool isIdPart(char32_t c);
[[nodiscard]] bool isLineTerminator(char16_t c);
[[nodiscard]] bool isJsSpace(char16_t c);

}  // namespace fbx::xweb::js
