// The JavaScript parser: ECMAScript 2020 scripts, by recursive descent, into the tree
// the interpreter walks. Arrow functions and destructuring assignment are found the way
// the spec's cover grammars describe: parsed as expressions, then reinterpreted.

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <utility>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <stdexcept>
#include <unordered_map>

#include "ast.h"
#include "regexp.h"
#include "xweb/js.h"

namespace fbx::xweb::js {

namespace {

constexpr int kMaxNesting = 4000;   // guard levels (one bracket of nesting is ~5); deeper is an error, not a crash

struct ParseError {
    std::string message;
    uint32_t line;
    uint32_t pos = 0;   // where in the source
};

// Whether a token's text is this literal. (Its length known here, not counted each time:
// a page's scripts are millions of tokens, each asked several of these.)
template <size_t N> [[gnu::always_inline]] inline bool eq(std::u16string_view v, const char16_t (&literal)[N]) {
    if (v.size() != N - 1) return false;
    for (size_t i = 0; i < N - 1; ++i)
        if (v[i] != literal[i]) return false;
    return true;
}

class Parser {
public:
    Parser(std::u16string_view src, Program& prog, bool strict) : src_(src), lex_(src), p_(prog), strict_(strict) {}

    void setModule() { lex_.module = true; }
    void setEvalContext(const EvalContext& e) {
        if (e.new_target) non_arrow_depth_ = 1;
        super_property_ok_ = e.super_property;
        super_call_ok_ = e.super_call;
        eval_privates_ = e.privates;
    }

    // A let-go function's body, again (readBody).
    void bodyAgain(FunctionInfo* fn, const LazyBody& at) {
        lex_.module = p_.module;
        lex_.reset(at.pos, at.line);
        fn_ = fn;
        strict_ = fn->strict;
        non_arrow_depth_ = at.new_target ? 1 : 0;
        super_property_ok_ = at.super_property;
        super_call_ok_ = at.super_call;
        no_in_ = at.no_in;
        std::vector<std::u16string> params;
        pushScope(&params);
        base_lexical_depth_ = lexical_.size();
        advance();
        fn->var_names.clear();
        fn->var_hashes.clear();
        fn->function_decls.clear();
        functionBody(fn);
    }
    void neverLazy() { lazy_ok_ = false; }

    // A helper's (readAlongside): the function expression at `begin`, what its body came to
    // left in Program::passed. Where it ended, or 0 if it isn't one that can be read there, or
    // it goes on past `stop`.
    size_t oneFunction(size_t begin, size_t stop) {
        if (lexical_.empty()) {
            fn_ = newFunction();
            pushScope(&around_);
            base_lexical_depth_ = lexical_.size();
            may_go_ = 1;   // (whatever's around it may be: its body is to be noted)
        }
        stop_at_ = stop;
        lex_.reset(begin, 1);
        advance();
        (void)functionExpression();
        p_.functions.resize(1);
        var_sets_.clear();
        return prev_end_;
    }

    Node* program() {
        FunctionInfo* top = newFunction();
        if (p_.module) {
            strict_ = true;
            top->is_async = true;   // top-level await
        }
        top->strict = strict_;
        p_.top = top;
        fn_ = top;
        advance();
        Node* root = p_.make(N::Program, cur_.line);
        auto lexical = std::make_shared<std::vector<std::u16string>>();
        pushScope(lexical.get());
        directives(top);
        while (cur_.type != Tok::Eof) {
            top_item_ = true;
            root->kids.push_back(statementListItem());
        }
        top_item_ = false;
        if (p_.module) checkModuleExports(root, *lexical);
        popScope();
        if (!lex_.error.empty()) fail(lex_.error);
        root->lexical = keepLexical(lexical);
        root->fn = top;
        return root;
    }

private:
    // ── Tokens ──

    [[noreturn]] void fail(const std::string& message) { throw ParseError{message, cur_.line, cur_.begin}; }

    bool regexAfter(const Token& t) const {
        // `yield /re/` and `await /re/`: operators there, so a regex may follow.
        if (t.type == Tok::Identifier && !t.escaped && fn_ &&
            ((eq(t.value, u"yield") && fn_->is_generator) || (eq(t.value, u"await") && fn_->is_async)))
            return true;
        switch (t.type) {
            case Tok::Number: case Tok::String: case Tok::Regex: case Tok::Identifier: case Tok::PrivateName: return false;
            case Tok::Template: return !t.template_tail;
            case Tok::Keyword: return !(eq(t.value, u"this") || eq(t.value, u"super") || eq(t.value, u"null") || eq(t.value, u"true") || eq(t.value, u"false"));
            // (After x++ or x--, a / divides: d++/2. A regex can't follow ++ or -- anyway.)
            case Tok::Punct: return !(eq(t.value, u")") || eq(t.value, u"]") || eq(t.value, u"}") || eq(t.value, u"++") || eq(t.value, u"--"));
            default: return true;
        }
    }

    void advance() {
        const bool regex = regex_next_ || (started_ ? regexAfter(cur_) : true);
        regex_next_ = false;
        started_ = true;
        prev_end_ = cur_.end;
        prev_line_ = cur_.line;
        cur_ = lex_.next(regex);
        p_.make_offset = cur_.begin;
        if (cur_.type == Tok::Eof && !lex_.error.empty()) fail(lex_.error);
    }

    // The ) closing an if, while or for head: what follows is a statement, so a / there
    // starts a regex (for (…) /re/.test(x) …), not a division.
    void expectHeadClose() {
        if (!is(u")")) expect(u")");
        regex_next_ = true;
        advance();
    }

    // After a } that ends a statement (a block, a function or class declaration, a
    // switch), a / starts a regex: `function f(){}/re/.test(s)`. The token after it was
    // read as a division; read it again.
    void slashStartsRegex() {
        if (cur_.type != Tok::Punct || (!eq(cur_.value, u"/") && !eq(cur_.value, u"/="))) return;
        const bool newline = cur_.newline_before;
        lex_.reset(cur_.begin, cur_.line);
        cur_ = lex_.next(true);
        cur_.newline_before = newline;
        p_.make_offset = cur_.begin;
        if (cur_.type == Tok::Eof && !lex_.error.empty()) fail(lex_.error);
    }

    Token peek() {
        const size_t pos = lex_.pos();
        const uint32_t line = lex_.line();
        Token t = lex_.next(regexAfter(cur_));
        lex_.reset(pos, line);
        lex_.error.clear();
        return t;
    }

    template <size_t N> [[nodiscard]] bool is(const char16_t (&punct)[N]) const { return cur_.type == Tok::Punct && eq(cur_.value, punct); }
    [[nodiscard]] bool is(std::u16string_view punct) const { return cur_.type == Tok::Punct && cur_.value == punct; }
    template <size_t N> [[nodiscard]] bool isKw(const char16_t (&kw)[N]) const { return cur_.type == Tok::Keyword && eq(cur_.value, kw); }
    template <size_t N> [[nodiscard]] bool isIdent(const char16_t (&name)[N]) const {
        return cur_.type == Tok::Identifier && !cur_.escaped && eq(cur_.value, name);
    }
    template <size_t N> bool eat(const char16_t (&punct)[N]) {
        if (!is(punct)) return false;
        advance();
        return true;
    }
    template <size_t N> void expect(const char16_t (&punct)[N]) {
        if (!eat(punct)) fail("expected '" + utf8(punct) + "' but found '" + utf8(cur_.value) + "'");
    }
    void semicolon() {
        if (eat(u";")) return;
        if (is(u"}") || cur_.type == Tok::Eof || cur_.newline_before) return;
        fail("missing ; before '" + utf8(cur_.value) + "'");
    }

    // Inside brackets and bodies, `in` is an operator again (a for head turns it off).
    struct InAllowed {
        Parser& p;
        bool saved;
        explicit InAllowed(Parser& parser) : p(parser), saved(parser.no_in_) { p.no_in_ = false; }
        ~InAllowed() { p.no_in_ = saved; }
    };

    struct Depth {
        Parser& p;
        explicit Depth(Parser& parser) : p(parser) {
            if (++p.depth_ > kMaxNesting) p.fail("too deeply nested");
            if (p.depth_ > p.deepest_) p.deepest_ = p.depth_;
        }
        ~Depth() { --p.depth_; }
    };

    FunctionInfo* newFunction() {
        // Whatever is being parsed now encloses the new function, which closes over it.
        if (fn_) fn_->scope_escapes = true;
        p_.functions.emplace_back();
        p_.functions.back().program = &p_;
        return &p_.functions.back();
    }

    static bool strictReserved(const std::u16string& n) {
        for (const char16_t* w : {u"implements", u"interface", u"let", u"package", u"private", u"protected", u"public", u"static"})
            if (n == w) return true;
        return false;
    }

    // A name used as an identifier where it may not be one.
    void checkName(const std::u16string& name, bool binding) {
        if (eq(name, u"yield") && (strict_ || fn_->is_generator)) fail("yield can't be a name here");
        if (eq(name, u"await") && (p_.module || fn_->is_async || static_await_)) fail("await can't be a name here");
        if (strict_ && strictReserved(name)) fail("'" + utf8(name) + "' is reserved in strict code");
        if (binding && strict_ && (eq(name, u"eval") || eq(name, u"arguments"))) fail("can't bind eval or arguments in strict code");
    }

    // A var declaration: hoisted to its function, through every block on the way,
    // which mustn't have a let, const or class of that name.
    // Whether a scope's lexical names include this one, by a set kept beside the list:
    // a list searched for every var was quadratic (YouTube's app declares tens of
    // thousands of them at its top level). The lists only grow, and live as long as the
    // parse, so each set catches up with its list's new names.
    bool inLexical(const std::vector<std::u16string>* list, const std::u16string& name) {
        auto& [synced, set] = lexical_sets_[list];
        if (list->size() < synced) {
            set.clear();
            synced = 0;
        }
        for (; synced < list->size(); ++synced) set.insert((*list)[synced]);
        return set.count(name) > 0;
    }

    void addVarDecl(const std::u16string& name) {
        for (size_t i = lexical_.size(); i-- > var_stop_;) {
            if (inLexical(lexical_[i], name)) fail("redeclaration of '" + utf8(name) + "'");
            scope_vars_[i].push_back(name);
        }
        addVar(name);
    }

    // A scope's lexical names, kept with the node that has them.
    const std::vector<std::u16string>* keepLexical(std::shared_ptr<std::vector<std::u16string>> lexical) {
        p_.making->lexicals.push_back(lexical);
        return lexical.get();
    }

    void pushScope(std::vector<std::u16string>* lexical) {
        lexical_.push_back(lexical);
        scope_vars_.emplace_back();
    }
    void popScope() {
        lexical_sets_.erase(lexical_.back());   // (another list may be there next)
        lexical_.pop_back();
        scope_vars_.pop_back();
    }

    void addVar(const std::u16string& name) {
        // (A set beside the list, as for lexical names: the list searched each time was
        // a twentieth of loading YouTube.)
        if (var_sets_[fn_].insert(name).second) fn_->var_names.push_back(name);
    }

    void addLexical(const std::u16string& name) {
        if (lexical_.empty()) return;
        auto& v = *lexical_.back();
        if (inLexical(&v, name)) fail("redeclaration of '" + utf8(name) + "'");
        if (const auto& vars = scope_vars_.back(); std::find(vars.begin(), vars.end(), name) != vars.end())
            fail("redeclaration of '" + utf8(name) + "'");
        if (eq(name, u"let")) fail("let can't be a lexically declared name");
        v.push_back(name);
    }

    // Names a pattern binds.
    void boundNames(Node* pattern, std::vector<std::u16string>& out) {
        if (!pattern) return;
        switch (pattern->kind) {
            case N::Identifier: out.push_back(pattern->str); break;
            case N::AssignPattern: boundNames(pattern->a, out); break;
            case N::Rest: boundNames(pattern->a, out); break;
            case N::ArrayPattern: for (Node* k : pattern->kids) boundNames(k, out); break;
            case N::ObjectPattern: for (Node* k : pattern->kids) boundNames(k->kind == N::PatternProperty ? k->b : k, out); break;
            default: break;
        }
    }

    bool directives(FunctionInfo* fn) {
        bool said = false;
        while (cur_.type == Tok::String) {
            const std::u16string_view raw = src_.substr(cur_.begin + 1, cur_.end - cur_.begin - 2);
            const Token t = peek();
            const bool alone = t.type == Tok::Eof || (t.type == Tok::Punct && (eq(t.value, u";") || eq(t.value, u"}"))) || t.newline_before;
            if (!alone) break;
            if (eq(raw, u"use strict")) {
                fn->strict = true;
                strict_ = true;
                said = true;
            }
            // Leave the string to be parsed as the statement it also is.
            break;
        }
        return said;
    }

    // ── Statements ──

    Node* statementListItem() {
        if (isKw(u"function") || (isIdent(u"async") && peekIsFunctionAfterAsync())) return functionDeclaration();
        if (isKw(u"class")) return classDeclaration();
        if (isKw(u"const") || (isIdent(u"let") && letStartsDeclaration())) return lexicalDeclaration(true);
        return statement();
    }

    // ── Modules ──

    // A name in an import or export list: any identifier name, or a string.
    std::u16string moduleExportName(bool* was_string = nullptr) {
        if (cur_.type == Tok::String || cur_.type == Tok::Identifier || cur_.type == Tok::Keyword) {
            if (was_string) *was_string = cur_.type == Tok::String;
            std::u16string name = cur_.value;
            advance();
            return name;
        }
        fail("expected a name");
    }

    std::u16string moduleSpecifier() {
        if (!isIdent(u"from")) fail("expected from");
        advance();
        if (cur_.type != Tok::String) fail("expected a module specifier string");
        std::u16string spec = cur_.value;
        advance();
        // Import attributes (with { type: "json" }), read and set aside.
        if (isKw(u"with") || (isIdent(u"assert") && !cur_.newline_before)) {
            advance();
            expect(u"{");
            while (!eat(u"}")) {
                if (cur_.type == Tok::Eof) fail("unterminated import attributes");
                advance();
            }
        }
        return spec;
    }

    std::u16string localName() {
        if (cur_.type != Tok::Identifier) fail("expected a name to bind");
        std::u16string n = cur_.value;
        if (eq(n, u"await") || eq(n, u"yield") || eq(n, u"let")) fail("'" + utf8(n) + "' can't be bound in a module");
        advance();
        return n;
    }

    Node* importSpec(const std::u16string& imported, const std::u16string& local) {
        if (std::find(import_names_.begin(), import_names_.end(), local) != import_names_.end()) fail("redeclaration of '" + utf8(local) + "'");
        import_names_.push_back(local);
        Node* sp = p_.make(N::ImportSpec, cur_.line);
        sp->str = imported;
        sp->str2 = local;
        return sp;
    }

    Node* importDeclaration() {
        Node* n = p_.make(N::ImportDecl, cur_.line);
        advance();   // import
        if (cur_.type == Tok::String) {
            n->str = cur_.value;
            advance();
            if (isKw(u"with")) {
                advance();
                expect(u"{");
                while (!eat(u"}")) {
                    if (cur_.type == Tok::Eof) fail("unterminated import attributes");
                    advance();
                }
            }
            semicolon();
            return n;
        }
        bool more = true;
        if (cur_.type == Tok::Identifier) {
            n->kids.push_back(importSpec(u"default", localName()));
            more = eat(u",");
        }
        if (more) {
            if (eat(u"*")) {
                if (!isIdent(u"as")) fail("expected as");
                advance();
                n->kids.push_back(importSpec(u"*", localName()));
            } else if (eat(u"{")) {
                while (!eat(u"}")) {
                    bool was_string = false;
                    const std::u16string imported = moduleExportName(&was_string);
                    std::u16string local = imported;
                    if (isIdent(u"as")) {
                        advance();
                        local = localName();
                    } else if (was_string || isKeywordName(imported)) {
                        fail("'" + utf8(imported) + "' needs `as` and a name to bind");
                    }
                    n->kids.push_back(importSpec(imported, local));
                    if (!is(u"}")) expect(u",");
                }
            } else {
                fail("expected an import list");
            }
        }
        n->str = moduleSpecifier();
        semicolon();
        return n;
    }

    static bool isKeywordName(const std::u16string& s) {
        static const char16_t* kWords[] = {u"break", u"case", u"catch", u"class", u"const", u"continue", u"debugger", u"default", u"delete",
                                           u"do", u"else", u"export", u"extends", u"finally", u"for", u"function", u"if", u"import", u"in",
                                           u"instanceof", u"new", u"return", u"super", u"switch", u"this", u"throw", u"try", u"typeof", u"var",
                                           u"void", u"while", u"with", u"null", u"true", u"false", u"enum"};
        for (const char16_t* k : kWords)
            if (s == k) return true;
        return false;
    }

    Node* exportDeclaration() {
        const uint32_t line = cur_.line;
        Node* n = p_.make(N::ExportDecl, line);
        advance();   // export
        if (eat(u"*")) {
            n->flags |= kNamespace;
            if (isIdent(u"as")) {
                advance();
                n->str2 = moduleExportName();
            }
            n->str = moduleSpecifier();
            semicolon();
            return n;
        }
        if (isKw(u"default")) {
            advance();
            n->flags |= kDefault;
            if (isKw(u"function") || (isIdent(u"async") && peekIsFunctionAfterAsync())) {
                // Named, it's a declaration (hoisted); anonymous, an expression named "default".
                Token t = peek();
                const bool named = isIdent(u"async") ? true : !(t.type == Tok::Punct);
                if (isIdent(u"async")) {
                    // async function NAME? Look past `function` and an optional `*`.
                    const size_t pos = lex_.pos();
                    const uint32_t lline = lex_.line();
                    Token a = lex_.next(false);
                    Token b = lex_.next(false);
                    if (b.type == Tok::Punct && eq(b.value, u"*")) b = lex_.next(false);
                    lex_.reset(pos, lline);
                    lex_.error.clear();
                    (void)a;
                    if (b.type == Tok::Punct) {
                        Node* f = functionExpression();
                        f->fn->name = u"default";
                        n->a = f;
                        n->flags |= kHoisted;
                        return n;
                    }
                    n->a = functionDeclaration();
                    return n;
                }
                if (t.type == Tok::Punct && eq(t.value, u"*")) {
                    // function* NAME?
                    const size_t pos = lex_.pos();
                    const uint32_t lline = lex_.line();
                    lex_.next(false);
                    Token b = lex_.next(false);
                    lex_.reset(pos, lline);
                    lex_.error.clear();
                    if (b.type == Tok::Punct) {
                        Node* f = functionExpression();
                        f->fn->name = u"default";
                        n->a = f;
                        n->flags |= kHoisted;
                        return n;
                    }
                    n->a = functionDeclaration();
                    return n;
                }
                if (named) {
                    n->a = functionDeclaration();
                } else {
                    Node* f = functionExpression();
                    f->fn->name = u"default";
                    n->a = f;
                    n->flags |= kHoisted;
                }
                return n;
            }
            if (isKw(u"class")) {
                const Token t = peek();
                if (t.type == Tok::Identifier) {
                    n->a = classDeclaration();
                    return n;
                }
            }
            Node* e = assignment();
            if ((e->kind == N::FunctionExpr || e->kind == N::Arrow || e->kind == N::ClassExpr) && e->fn && e->str.empty() && e->fn->name.empty())
                e->fn->name = u"default";
            n->a = e;
            semicolon();
            return n;
        }
        if (eat(u"{")) {
            while (!eat(u"}")) {
                Node* sp = p_.make(N::ExportSpec, cur_.line);
                sp->str = moduleExportName();
                sp->str2 = sp->str;
                if (isIdent(u"as")) {
                    advance();
                    sp->str2 = moduleExportName();
                }
                n->kids.push_back(sp);
                if (!is(u"}")) expect(u",");
            }
            if (isIdent(u"from")) n->str = moduleSpecifier();
            semicolon();
            return n;
        }
        if (isKw(u"var")) {
            n->a = variableDeclaration(kVar, true);
            semicolon();
        } else if (isKw(u"const") || (isIdent(u"let") && letStartsDeclaration())) {
            n->a = lexicalDeclaration(true);
        } else if (isKw(u"function") || (isIdent(u"async") && peekIsFunctionAfterAsync())) {
            n->a = functionDeclaration();
        } else if (isKw(u"class")) {
            n->a = classDeclaration();
        } else {
            fail("unexpected '" + utf8(cur_.value) + "' after export");
        }
        return n;
    }

    void checkModuleExports(Node* root, const std::vector<std::u16string>& lexical) {
        std::vector<std::u16string> declared = lexical;
        declared.insert(declared.end(), p_.top->var_names.begin(), p_.top->var_names.end());
        declared.insert(declared.end(), import_names_.begin(), import_names_.end());
        std::vector<std::u16string> exported;
        const auto add = [&](const std::u16string& name) {
            if (std::find(exported.begin(), exported.end(), name) != exported.end()) fail("'" + utf8(name) + "' is exported twice");
            exported.push_back(name);
        };
        for (Node* s : root->kids) {
            if (s->kind != N::ExportDecl) continue;
            if (s->flags & kDefault) {
                add(u"default");
                continue;
            }
            if (s->flags & kNamespace) {
                if (!s->str2.empty()) add(s->str2);
                continue;
            }
            if (s->a) {
                std::vector<std::u16string> names;
                if (s->a->kind == N::VarDecl) for (Node* d : s->a->kids) boundNames(d->a, names);
                else names.push_back(s->a->str);
                for (const auto& n : names) add(n);
                continue;
            }
            for (Node* sp : s->kids) {
                add(sp->str2);
                if (s->str.empty() && std::find(declared.begin(), declared.end(), sp->str) == declared.end())
                    fail("export of '" + utf8(sp->str) + "', which isn't declared");
            }
        }
    }

    bool peekIsFunctionAfterAsync() {
        const Token t = peek();
        return t.type == Tok::Keyword && eq(t.value, u"function") && !t.newline_before;
    }

    bool letStartsDeclaration() {
        const Token t = peek();
        return t.type == Tok::Identifier || (t.type == Tok::Punct && (eq(t.value, u"[") || eq(t.value, u"{"))) ||
               (t.type == Tok::Keyword && (eq(t.value, u"yield") || eq(t.value, u"await")));
    }

    Node* statement() {
        Depth guard(*this);
        const uint32_t line = cur_.line;
        const bool top_item = top_item_;
        top_item_ = false;
        const bool loop_body = loop_body_next_;
        loop_body_next_ = false;
        if (is(u"{")) return block();
        if (is(u";")) {
            advance();
            return p_.make(N::Empty, line);
        }
        if (cur_.type == Tok::Keyword) {
            const std::u16string& k = cur_.value;
            if (eq(k, u"var")) {
                Node* n = variableDeclaration(kVar, true);
                semicolon();
                return n;
            }
            if (eq(k, u"if")) return ifStatement();
            if (eq(k, u"for")) return forStatement();
            if (eq(k, u"while")) {
                advance();
                Node* n = p_.make(N::While, line);
                expect(u"(");
                n->a = expression();
                expectHeadClose();
                n->b = loopBody();
                return n;
            }
            if (eq(k, u"do")) {
                advance();
                Node* n = p_.make(N::DoWhile, line);
                n->a = loopBody();
                if (!isKw(u"while")) fail("expected while");
                advance();
                expect(u"(");
                n->b = expression();
                expect(u")");
                eat(u";");   // a do-while's semicolon is always optional
                return n;
            }
            if (eq(k, u"return")) {
                if (fn_ == p_.top || fn_ == static_block_fn_) fail("return outside a function");
                advance();
                Node* n = p_.make(N::Return, line);
                if (!is(u";") && !is(u"}") && cur_.type != Tok::Eof && !cur_.newline_before) n->a = expression();
                semicolon();
                return n;
            }
            if (eq(k, u"break") || eq(k, u"continue")) {
                const bool brk = eq(k, u"break");
                advance();
                Node* n = p_.make(brk ? N::Break : N::Continue, line);
                if (cur_.type == Tok::Identifier && !cur_.newline_before) {
                    n->str = cur_.value;
                    if (std::find(labels_.begin(), labels_.end(), n->str) == labels_.end()) fail("no label '" + utf8(n->str) + "' here");
                    advance();
                } else if (brk ? (loop_depth_ == 0 && breakable_depth_ == 0) : loop_depth_ == 0) {
                    fail(brk ? "break outside a loop or switch" : "continue outside a loop");
                }
                if (!brk && loop_depth_ == 0) fail("continue outside a loop");
                semicolon();
                return n;
            }
            if (eq(k, u"throw")) {
                advance();
                if (cur_.newline_before) fail("no line break is allowed after throw");
                Node* n = p_.make(N::Throw, line);
                n->a = expression();
                semicolon();
                return n;
            }
            if (eq(k, u"try")) return tryStatement();
            if (eq(k, u"switch")) return switchStatement();
            if (eq(k, u"debugger")) {
                advance();
                semicolon();
                return p_.make(N::Debugger, line);
            }
            if (eq(k, u"function")) {
                // In sloppy code, a function declaration where only a statement may go.
                return functionDeclaration();
            }
            if (eq(k, u"with")) {
                // Sloppy code's object scope: names inside are looked up on the object first.
                if (strict_) fail("with isn't allowed in strict mode");
                advance();
                Node* n = p_.make(N::With, line);
                expect(u"(");
                n->a = expression();
                expectHeadClose();
                n->b = loopBody();   // a statement, not a declaration (as a loop's body)
                return n;
            }
            if (eq(k, u"import") || eq(k, u"export")) {
                const Token t = peek();
                if (!(eq(k, u"import") && t.type == Tok::Punct && (eq(t.value, u"(") || eq(t.value, u".")))) {
                    if (!p_.module) fail(utf8(k) + " is only valid in a module");
                    if (!top_item || fn_ != p_.top || lexical_.size() != 1) fail(utf8(k) + " is only valid at a module's top level");
                    return eq(k, u"import") ? importDeclaration() : exportDeclaration();
                }
            }
        }
        // A label.
        if (cur_.type == Tok::Identifier) {
            const char16_t next = lex_.nextChar();   // (or a comment, first)
            const Token t = next == u':' || next == u'/' || next == u'<' || next == u'-' ? peek() : Token();
            if (t.type == Tok::Punct && eq(t.value, u":")) {
                Node* n = p_.make(N::Labeled, line);
                n->str = cur_.value;
                checkName(n->str, false);
                if (std::find(labels_.begin(), labels_.end(), n->str) != labels_.end()) fail("the label '" + utf8(n->str) + "' is already in use");
                advance();
                advance();
                labels_.push_back(n->str);
                if (isKw(u"function")) {
                    if (strict_ || loop_body) fail("a labelled function isn't allowed here");
                    n->a = functionDeclaration();
                } else {
                    loop_body_next_ = loop_body;
                    n->a = statement();
                }
                labels_.pop_back();
                return n;
            }
        }
        Node* n = p_.make(N::ExprStmt, line);
        n->a = expression();
        semicolon();
        return n;
    }

    Node* loopBody() {
        if (isKw(u"function") || isKw(u"class") || isKw(u"const") || (isIdent(u"let") && peek().type == Tok::Punct && eq(peek().value, u"[")) ||
            (isIdent(u"async") && peekIsFunctionAfterAsync()))
            fail("a declaration isn't allowed as a loop's body");
        ++loop_depth_;
        loop_body_next_ = true;
        Node* body = statement();
        --loop_depth_;
        return body;
    }

    Node* block() {
        Node* n = p_.make(N::Block, cur_.line);
        expect(u"{");
        auto lexical = std::make_shared<std::vector<std::u16string>>();
        pushScope(lexical.get());
        while (!is(u"}")) {
            if (cur_.type == Tok::Eof) fail("missing }");
            n->kids.push_back(statementListItem());
        }
        popScope();
        advance();
        slashStartsRegex();
        if (!lexical->empty()) n->lexical = keepLexical(lexical);
        return n;
    }

    Node* variableDeclaration(uint32_t kind, bool allow_in) {
        Node* n = p_.make(N::VarDecl, cur_.line);
        n->flags = kind;
        advance();
        do {
            Node* d = p_.make(N::Declarator, cur_.line);
            d->a = bindingTarget();
            std::vector<std::u16string> names;
            boundNames(d->a, names);
            for (const auto& name : names) {
                if (eq(name, u"let") && kind != kVar) fail("let can't be a name here");
                if (kind == kVar) addVarDecl(name);
                else addLexical(name);
            }
            if (eat(u"=")) {
                const bool saved = no_in_;
                no_in_ = !allow_in;
                d->b = assignment();
                no_in_ = saved;
                nameAnonymous(d->b, d->a);
            } else if (kind == kConst && allow_in) {
                fail("const needs a value");
            } else if (d->a->kind != N::Identifier && allow_in) {
                fail("a destructuring declaration needs a value");
            }
            n->kids.push_back(d);
        } while (eat(u","));
        return n;
    }

    Node* lexicalDeclaration(bool needs_semicolon) {
        const uint32_t kind = isKw(u"const") ? kConst : kLet;
        Node* n = variableDeclaration(kind, true);
        if (needs_semicolon) semicolon();
        return n;
    }

    // `function () {}` assigned to a name takes it: function names come from bindings.
    static void nameAnonymous(Node* value, Node* target) {
        if (!value || !target || target->kind != N::Identifier) return;
        if ((value->kind == N::FunctionExpr || value->kind == N::Arrow || value->kind == N::ClassExpr) && value->fn &&
            value->fn->name.empty() && value->str.empty())
            value->fn->name = target->str;
        if (value->kind == N::ClassExpr && value->str.empty() && value->fn) value->fn->name = target->str;
    }

    Node* ifStatement() {
        Node* n = p_.make(N::If, cur_.line);
        advance();
        expect(u"(");
        n->a = expression();
        expectHeadClose();
        n->b = isKw(u"function") ? functionDeclaration() : statement();
        if (isKw(u"else")) {
            advance();
            n->c = isKw(u"function") ? functionDeclaration() : statement();
        }
        return n;
    }

    Node* forStatement() {
        const uint32_t line = cur_.line;
        advance();
        bool for_await = false;
        if (isIdent(u"await")) {
            if (!fn_->is_async) fail("for await is only valid in async functions and modules");
            for_await = true;
            advance();
        }
        expect(u"(");
        // The loop's own scope, for let and const in its head.
        auto lexical = std::make_shared<std::vector<std::u16string>>();
        pushScope(lexical.get());
        Node* init = nullptr;
        uint32_t decl = 0;
        if (is(u";")) {
        } else if (isKw(u"var") || isKw(u"const") || (isIdent(u"let") && letStartsDeclaration())) {
            decl = isKw(u"var") ? kVar : isKw(u"const") ? kConst : kLet;
            init = variableDeclaration(decl, false);
        } else {
            const bool saved = no_in_;
            no_in_ = true;
            init = expression();
            no_in_ = saved;
        }
        Node* n = nullptr;
        if (init && (isKw(u"in") || isIdent(u"of"))) {
            const bool of = isIdent(u"of");
            n = p_.make(of ? N::ForOf : N::ForIn, line);
            n->flags = decl;
            if (decl) {
                if (init->kids.size() != 1) fail("a for-in or for-of declares one name");
                if (init->kids[0]->b && (of || decl != kVar || strict_ || init->kids[0]->a->kind != N::Identifier)) fail("a for-in or for-of name can't have a value");
                n->a = init->kids[0]->a;
            } else {
                n->a = toPattern(init, false);
            }
            advance();
            n->b = of ? assignment() : expression();
            expectHeadClose();
            n->c = loopBody();
        } else {
            n = p_.make(N::For, line);
            n->a = init;
            if (init && decl) {
                for (Node* d : init->kids)
                    if (!d->b && (decl == kConst || d->a->kind != N::Identifier)) fail("missing a value in the declaration");
            }
            expect(u";");
            if (!is(u";")) n->b = expression();
            expect(u";");
            if (!is(u")")) n->c = expression();
            expectHeadClose();
            n->d = loopBody();
        }
        popScope();
        if (!lexical->empty()) n->lexical = keepLexical(lexical);
        if (for_await) {
            if (n->kind != N::ForOf) fail("for await needs of");
            n->flags |= kAwait;
        }
        return n;
    }

    Node* tryStatement() {
        Node* n = p_.make(N::Try, cur_.line);
        advance();
        n->a = block();
        if (isKw(u"catch")) {
            advance();
            if (eat(u"(")) {
                n->b = bindingTarget();
                expect(u")");
            }
            n->c = block();
        }
        if (isKw(u"finally")) {
            advance();
            n->d = block();
        }
        if (!n->c && !n->d) fail("try needs catch or finally");
        return n;
    }

    Node* switchStatement() {
        struct Breakable {
            int& d;
            explicit Breakable(int& depth) : d(depth) { ++d; }
            ~Breakable() { --d; }
        } breakable(breakable_depth_);
        Node* n = p_.make(N::Switch, cur_.line);
        advance();
        expect(u"(");
        n->a = expression();
        expect(u")");
        expect(u"{");
        auto lexical = std::make_shared<std::vector<std::u16string>>();
        pushScope(lexical.get());
        bool seen_default = false;
        while (!eat(u"}")) {
            Node* c = p_.make(N::Case, cur_.line);
            if (isKw(u"case")) {
                advance();
                c->a = expression();
            } else if (isKw(u"default")) {
                if (seen_default) fail("more than one default in a switch");
                seen_default = true;
                advance();
            } else {
                fail("expected case or default");
            }
            expect(u":");
            while (!isKw(u"case") && !isKw(u"default") && !is(u"}")) {
                if (cur_.type == Tok::Eof) fail("missing }");
                c->kids.push_back(statementListItem());
            }
            n->kids.push_back(c);
        }
        popScope();
        slashStartsRegex();
        if (!lexical->empty()) n->lexical = keepLexical(lexical);
        return n;
    }

    // ── Functions and classes ──

    Node* functionDeclaration() {
        const uint32_t line = cur_.line;
        const uint32_t begin = cur_.begin;
        bool is_async = false;
        if (isIdent(u"async")) {
            is_async = true;
            advance();
        }
        advance();   // function
        const bool generator = eat(u"*");
        if (cur_.type != Tok::Identifier && !(cur_.type == Tok::Keyword && (eq(cur_.value, u"yield") || eq(cur_.value, u"await")))) fail("a function declaration needs a name");
        checkName(cur_.value, true);
        Node* n = p_.make(N::FunctionDecl, line);
        n->str = cur_.value;
        advance();
        n->fn = functionRest(n->str, false, false, begin, is_async, generator);
        // Hoisted: in a function's body, with the var names; in a block, at the block's start.
        if (lexical_.size() <= base_lexical_depth_ + 1) {
            if (p_.module && fn_ == p_.top) {
                addLexical(n->str);   // a module's top-level functions are lexical: no duplicates
            } else {
                const auto& lex = *lexical_.back();
                if (std::find(lex.begin(), lex.end(), n->str) != lex.end()) fail("redeclaration of '" + utf8(n->str) + "'");
                scope_vars_.back().push_back(n->str);
            }
            addVar(n->str);
            fn_->function_decls.push_back(n);
        } else if (!strict_) {
            addVar(n->str);   // and visible to the function, as browsers do (Annex B; not in strict code)
        }
        slashStartsRegex();
        return n;
    }

    // Parameters and body; the current token is the "(".
    FunctionInfo* functionRest(const std::u16string& name, bool method, bool arrow_unused, uint32_t begin, bool is_async = false, bool generator = false) {
        (void)arrow_unused;
        FunctionInfo* fn = newFunction();
        fn->name = name;
        fn->is_method = method;
        // Known before the body: it decides what `yield` and `await` mean there.
        fn->is_async = is_async;
        fn->is_generator = generator;
        fn->source = src_.substr(begin);   // (to its end, once that's known)
        FunctionInfo* outer = fn_;
        const bool outer_strict = strict_;
        const size_t outer_base = base_lexical_depth_;
        const bool derived_ctor = derived_ctor_next_;
        derived_ctor_next_ = false;
        // (A constructor is kept: its class's fields are still to come, and are part of it.)
        const bool ctor = std::exchange(ctor_next_, false);
        FunctionContext context(*this, false, method, derived_ctor);
        const bool outer_block = static_block_, outer_await = static_await_;
        static_block_ = static_await_ = false;   // a function inside a static block is its own
        fn_ = fn;
        fn->strict = strict_;
        auto params_scope = std::make_shared<std::vector<std::u16string>>();
        pushScope(params_scope.get());
        base_lexical_depth_ = lexical_.size();
        InAllowed in(*this);
        expect(u"(");
        in_params_ = true;
        formalParameters(fn, u")");
        in_params_ = false;
        expect(u")");
        functionBody(fn, ctor || calledAtOnce(begin) ? Keep::Yes : Keep::IfUsed);
        popScope();
        static_block_ = outer_block;
        static_await_ = outer_await;
        base_lexical_depth_ = outer_base;
        fn_ = outer;
        strict_ = outer_strict;
        fn->source = src_.substr(begin, prev_end_ - begin);
        return fn;
    }

    void formalParameters(FunctionInfo* fn, const char16_t* close) {
        bool seen_default = false;
        while (!is(close)) {
            if (eat(u"...")) {
                Node* r = p_.make(N::Rest, cur_.line);
                r->a = bindingTarget();
                fn->params.push_back(r);
                fn->simple_params = false;
                if (!is(close)) fail("a rest parameter must be last");
                break;
            }
            Node* target = bindingTarget();
            if (target->kind != N::Identifier) fn->simple_params = false;
            if (eat(u"=")) {
                Node* ap = p_.make(N::AssignPattern, target->line);
                ap->a = target;
                ap->b = assignment();
                nameAnonymous(ap->b, target);
                target = ap;
                fn->simple_params = false;
                seen_default = true;
            }
            if (!seen_default && target->kind != N::Rest) ++fn->length;
            fn->params.push_back(target);
            if (!is(close)) expect(u",");
        }
    }

    // Whether the function starting here looks called where it is, `(function () {…})()`
    // or `!function () {…}()`: its body is wanted at once. (A callback, `f(function () {…})`,
    // needn't be.)
    [[nodiscard]] bool calledAtOnce(uint32_t begin) const { return calledAtOnce(src_, begin); }
public:
    [[nodiscard]] static bool calledAtOnce(std::u16string_view src_, size_t begin) {
        size_t i = begin;
        const auto back = [&] {
            while (i > 0 && (src_[i - 1] == u' ' || src_[i - 1] == u'\n' || src_[i - 1] == u'\r' || src_[i - 1] == u'\t')) --i;
            return i > 0 ? src_[--i] : u'\0';
        };
        const char16_t before = back();
        if (before == u'!' || before == u'~' || before == u'+' || before == u'-') return true;
        if (before != u'(') return false;
        const char16_t outside = back();
        return !(outside == u')' || outside == u']' || outside == u'_' || outside == u'$' || outside >= 0x80 ||
                 (outside >= u'0' && outside <= u'9') || (outside >= u'a' && outside <= u'z') || (outside >= u'A' && outside <= u'Z'));
    }

private:
    // Where a function starts, its parameters read (an arrow's isn't said).
    [[nodiscard]] uint32_t startOf(const FunctionInfo* fn) const {
        return fn->source.data() ? static_cast<uint32_t>(fn->source.data() - src_.data()) : std::numeric_limits<uint32_t>::max();
    }

    // Lets a body just read go: see LazyBody.
    void letGo(FunctionInfo* fn, uint32_t pos, uint32_t line, uint32_t end, uint32_t end_line, bool no_in, bool was_strict,
               size_t had_functions) {
        if (!surveyFunction(p_, fn)) return;
        // (A direct eval in a class may ask for its private names.)
        if (!private_scopes_.empty() && (!fn->names || fn->names->eval)) return;
        fn->lazy = std::make_unique<LazyBody>(LazyBody{&p_, pos, line, non_arrow_depth_ > 0, super_property_ok_, super_call_ok_, no_in});
        // (Only a function that may be let go as well reads this one again.)
        if (may_go_ > 0) {
            PassedBody& b = p_.passed[pos];
            b = PassedBody{end, end_line, line, startOf(fn), fn->is_async, fn->is_generator, deepest_ - depth_, non_arrow_depth_ > 0, super_property_ok_, super_call_ok_, no_in, was_strict,
                           fn->strict, fn->uses_arguments, fn->own_arguments, fn->uses_this, fn->scope_escapes, fn->names};
        }
        fn->body = nullptr;
        fn->function_decls.clear();
        while (p_.functions.size() > had_functions) {
            var_sets_.erase(&p_.functions.back());
            p_.functions.pop_back();
        }
        fn->own.reset();
    }
    // Passes over a body read before and let go, in the same surroundings: true at the token
    // after its "}", with the function as letGo left it.
    bool passOver(FunctionInfo* fn) {
        const auto it = p_.passed.find(cur_.begin);
        if (it == p_.passed.end()) return false;
        PassedBody& b = it->second;
        if (b.new_target != (non_arrow_depth_ > 0) || b.super_property != super_property_ok_ || b.super_call != super_call_ok_ ||
            b.no_in != no_in_ || b.was_strict != strict_ || b.start != startOf(fn) || b.is_async != fn->is_async || b.is_generator != fn->is_generator)
            return false;
        fn->lazy = std::make_unique<LazyBody>(LazyBody{&p_, cur_.begin, cur_.line, b.new_target, b.super_property, b.super_call, b.no_in});
        fn->strict = strict_ = b.strict;
        fn->uses_arguments = b.uses_arguments;
        fn->own_arguments = b.own_arguments;
        fn->uses_this = b.uses_this;
        fn->scope_escapes = b.scope_escapes;
        deepest_ = std::max(deepest_, depth_ + b.deep);
        lex_.reset(b.end, b.end_line - b.line + cur_.line);   // (a helper counts from its own start)
        if (may_go_ > 0) {
            fn->names = b.names;
        } else {   // (what's around it stays: nobody comes by again)
            fn->names = std::move(b.names);
            p_.passed.erase(it);
        }
        cur_ = lex_.next(false);
        advance();
        return true;
    }
    static size_t lazyMin() {
        static const size_t min = [] {
            if (std::getenv("XWEB_NO_LAZY")) return std::numeric_limits<size_t>::max();
            const char* s = std::getenv("XWEB_LAZY_MIN");   // (0: every function, for testing)
            return s ? static_cast<size_t>(std::atol(s)) : size_t{30};
        }();
        return min;
    }
    [[nodiscard]] size_t privateUses() const { return private_scopes_.empty() ? 0 : private_scopes_.back().uses.size(); }

    enum class Keep { Yes, IfUsed };
    void functionBody(FunctionInfo* fn, Keep keep = Keep::Yes) {
        const bool may_go = keep == Keep::IfUsed && lazy_ok_;
        if (may_go && !p_.passed.empty() && passOver(fn)) return;
        const uint32_t body_pos = cur_.begin, body_line = cur_.line;
        const bool body_no_in = no_in_, body_strict = strict_;
        if (may_go) ++may_go_;
        const size_t had_functions = p_.functions.size(), had_uses = privateUses();
        // Its nodes in an arena of its own.
        struct Making {
            Program& p;
            NodeArena* outer;
            ~Making() { p.making = outer; }
        } making{p_, p_.making};
        fn->own = std::make_unique<NodeArena>();
        p_.making = fn->own.get();
        const int outer_deepest = std::exchange(deepest_, depth_);
        expect(u"{");
        Node* body = p_.make(N::Block, cur_.line);
        auto lexical = std::make_shared<std::vector<std::u16string>>();
        pushScope(lexical.get());
        const size_t saved_stop = var_stop_;
        var_stop_ = lexical_.size() - 1;
        const bool saved_top = in_function_;
        in_function_ = true;
        if (directives(fn) && !fn->simple_params) fail("\"use strict\" isn't allowed in a function with non-simple parameters");
        // The parameters can't be declared again with let, const or class.
        {
            std::vector<std::u16string> params;
            for (Node* p : fn->params) boundNames(p, params);
            scope_vars_.back() = params;
        }
        while (!is(u"}")) {
            if (cur_.type == Tok::Eof) fail("missing } at the end of a function");
            if (cur_.begin > stop_at_) fail("too long for a helper");
            body->kids.push_back(statementListItem());
        }
        in_function_ = saved_top;
        var_stop_ = saved_stop;
        popScope();
        const uint32_t body_end = cur_.begin, body_end_line = cur_.line;
        advance();
        if (!lexical->empty()) body->lexical = keepLexical(lexical);
        fn->body = body;
        checkParams(fn);
        if (may_go) --may_go_;
        // (Not one with private names: they're looked up when their class ends. Nor one
        // nested deep: it may be called first with little of the stack left.)
        if (may_go && privateUses() == had_uses && deepest_ - depth_ <= kLazyNesting && prev_end_ - body_pos >= lazyMin())
            letGo(fn, body_pos, body_line, body_end, body_end_line, body_no_in, body_strict, had_functions);
        deepest_ = std::max(outer_deepest, deepest_);
    }

    // Duplicate parameters, and names a strict body forbids (it can make the function
    // strict after its parameters were read).
    void checkParams(FunctionInfo* fn) {
        std::vector<std::u16string> names;
        for (Node* p : fn->params) boundNames(p, names);
        for (size_t i = 0; i < names.size(); ++i) {
            if (fn->strict) {
                if (names[i] == u"eval" || names[i] == u"arguments") fail("can't bind eval or arguments in strict code");
                if (names[i] == u"yield" || strictReserved(names[i])) fail("'" + utf8(names[i]) + "' is reserved in strict code");
            }
            if ((fn->strict || !fn->simple_params || fn->arrow || fn->is_method) &&
                std::find(names.begin() + static_cast<std::ptrdiff_t>(i) + 1, names.end(), names[i]) != names.end())
                fail("duplicate parameter '" + utf8(names[i]) + "'");
        }
    }

    // What a function's body doesn't inherit from around it.
    struct FunctionContext {
        Parser& p;
        std::vector<std::u16string> labels;
        int loops, breakables, non_arrows;
        bool params, super_prop, super_call, top_item, loop_body;
        FunctionContext(Parser& parser, bool arrow, bool method, bool derived_ctor)
            : p(parser), labels(std::move(parser.labels_)), loops(parser.loop_depth_), breakables(parser.breakable_depth_),
              non_arrows(parser.non_arrow_depth_), params(parser.in_params_), super_prop(parser.super_property_ok_),
              super_call(parser.super_call_ok_), top_item(parser.top_item_), loop_body(parser.loop_body_next_) {
            p.labels_.clear();
            p.loop_depth_ = p.breakable_depth_ = 0;
            p.in_params_ = false;
            p.top_item_ = p.loop_body_next_ = false;
            if (!arrow) {
                ++p.non_arrow_depth_;
                p.super_property_ok_ = method;
                p.super_call_ok_ = derived_ctor;
            }
        }
        ~FunctionContext() {
            p.labels_ = std::move(labels);
            p.loop_depth_ = loops;
            p.breakable_depth_ = breakables;
            p.non_arrow_depth_ = non_arrows;
            p.in_params_ = params;
            p.super_property_ok_ = super_prop;
            p.super_call_ok_ = super_call;
            p.top_item_ = top_item;
            p.loop_body_next_ = loop_body;
        }
    };

    Node* classDeclaration() {
        const uint32_t line = cur_.line;
        const uint32_t begin = cur_.begin;
        advance();
        if (cur_.type != Tok::Identifier) fail("a class declaration needs a name");
        {
            const bool saved = strict_;
            strict_ = true;
            checkName(cur_.value, true);
            strict_ = saved;
        }
        Node* n = p_.make(N::ClassDecl, line);
        n->str = cur_.value;
        addLexical(n->str);
        advance();
        classTail(n, begin);
        slashStartsRegex();
        return n;
    }

    // A class's static { ... }, as a method with no parameters whose body it is.
    FunctionInfo* staticBlock(uint32_t begin) {
        FunctionInfo* fn = newFunction();
        fn->is_method = true;
        FunctionInfo* outer = fn_;
        const bool outer_strict = strict_;
        const size_t outer_base = base_lexical_depth_;
        FunctionContext context(*this, false, true, false);
        fn_ = fn;
        fn->strict = true;
        // Inside: no await as a name, no arguments, no return (arrows in it included).
        const bool outer_block = static_block_, outer_await = static_await_;
        FunctionInfo* const outer_block_fn = static_block_fn_;
        static_block_ = static_await_ = true;
        static_block_fn_ = fn;
        auto params_scope = std::make_shared<std::vector<std::u16string>>();
        pushScope(params_scope.get());
        base_lexical_depth_ = lexical_.size();
        InAllowed in(*this);
        functionBody(fn);
        popScope();
        static_block_ = outer_block;
        static_await_ = outer_await;
        static_block_fn_ = outer_block_fn;
        base_lexical_depth_ = outer_base;
        fn_ = outer;
        strict_ = outer_strict;
        fn->source = src_.substr(begin, prev_end_ - begin);
        return fn;
    }

    // `extends` and the body; n->a is the superclass, n->kids the methods and fields,
    // n->fn the constructor.
    void classTail(Node* n, uint32_t begin) {
        const bool saved_strict = strict_;
        strict_ = true;   // a class's code is always strict
        if (isKw(u"extends")) {
            advance();
            n->a = leftHandSide();
        }
        expect(u"{");
        private_scopes_.emplace_back();
        FunctionInfo* ctor = nullptr;
        while (!eat(u"}")) {
            if (eat(u";")) continue;
            Node* m = p_.make(N::Method, cur_.line);
            const uint32_t mbegin = cur_.begin;
            if (isIdent(u"static")) {
                const Token t = peek();
                if (!(t.type == Tok::Punct && (eq(t.value, u"(") || eq(t.value, u"=")))) {
                    advance();
                    m->flags |= kStatic;
                    if (is(u"{")) {
                        // static { ... }: run once, with the class as this, its own var scope.
                        m->flags |= kField | kStaticBlock;
                        m->fn = staticBlock(mbegin);
                        n->kids.push_back(m);
                        continue;
                    }
                }
            }
            bool is_async = false, generator = false;
            if (isIdent(u"async")) {
                const Token t = peek();
                if (!(t.type == Tok::Punct && (eq(t.value, u"(") || eq(t.value, u"="))) && !t.newline_before) {
                    is_async = true;
                    advance();
                }
            }
            if (eat(u"*")) generator = true;
            if ((isIdent(u"get") || isIdent(u"set")) && !is_async && !generator) {
                const Token t = peek();
                if (!(t.type == Tok::Punct && (eq(t.value, u"(") || eq(t.value, u"=") || eq(t.value, u";") || eq(t.value, u"}")))) {
                    m->flags |= isIdent(u"get") ? kGetter : kSetter;
                    advance();
                }
            }
            const bool is_private = cur_.type == Tok::PrivateName;
            propertyName(m);
            if (is_private) declarePrivate(m, is(u"("));
            if (is(u"(")) {
                const bool is_ctor = !(m->flags & (kStatic | kComputed)) && eq(m->str, u"constructor") && m->a == nullptr;
                derived_ctor_next_ = is_ctor && n->a != nullptr;
                ctor_next_ = is_ctor;
                FunctionInfo* f = functionRest(m->str, true, false, mbegin, is_async, generator);
                f->is_async = is_async;
                f->is_generator = generator;
                if (is_ctor) {
                    if (m->flags & (kGetter | kSetter) || is_async || generator) fail("a class constructor can't be a getter, setter, async or generator");
                    if (ctor) fail("a class has one constructor");
                    ctor = f;
                    continue;
                }
                m->fn = f;
                n->kids.push_back(m);
                continue;
            }
            // A field: `name = value;` or `name;`.
            m->flags |= kField;
            if (eat(u"=")) {
                FunctionInfo* init = newFunction();
                init->is_method = true;
                init->arrow = false;
                init->strict = true;
                FunctionInfo* outer = fn_;
                // Like a method's body: super.x is allowed (super() isn't), arguments isn't.
                FunctionContext context(*this, false, true, false);
                fn_ = init;
                m->b = assignment();
                fn_ = outer;
                m->fn = init;
            }
            semicolon();
            n->kids.push_back(m);
        }
        auto for_eval = endPrivateScope();
        if (!ctor) {
            ctor = newFunction();
            ctor->body = p_.make(N::Block, n->line);
            ctor->strict = true;
            if (n->a) {
                // A derived class's default: constructor(...args) { super(...args); }
                Node* rest = p_.make(N::Rest, n->line);
                rest->a = p_.make(N::Identifier, n->line);
                rest->a->str = u"args";
                ctor->params.push_back(rest);
                ctor->simple_params = false;
                Node* call = p_.make(N::Call, n->line);
                call->a = p_.make(N::Super, n->line);
                Node* spread = p_.make(N::Spread, n->line);
                spread->a = p_.make(N::Identifier, n->line);
                spread->a->str = u"args";
                call->kids.push_back(spread);
                Node* stmt = p_.make(N::ExprStmt, n->line);
                stmt->a = call;
                ctor->body->kids.push_back(stmt);
            }
        }
        ctor->name = n->str;
        ctor->is_class_constructor = true;
        ctor->derived = n->a != nullptr;
        for (Node* m : n->kids)
            if ((m->flags & kField) && !(m->flags & kStatic)) ctor->fields.push_back(m);
        ctor->source = src_.substr(begin, prev_end_ - begin);
        ctor->eval_privates = std::move(for_eval);
        n->fn = ctor;
        strict_ = saved_strict;
    }

    // Private names. What's used in a class may be declared further on in it, or by a class
    // around it, so each use is kept until its class ends; there it's given the key of the
    // class that has it (PropertyKey's isPrivateKey), or handed to the one around.
    struct PrivateScope {
        std::vector<Node*> uses;
        bool eval = false;   // an eval is named in it
        std::map<std::u16string, int> declared;   // which kinds: 1 a getter, 2 a setter, 4 static, 8 anything else
    };
    std::vector<PrivateScope> private_scopes_;
    std::vector<std::pair<std::u16string, std::u16string>> eval_privates_;   // EvalContext's
    // In none of the classes here: one around the eval this is, or a mistake.
    void outerPrivate(Node* n) {
        for (const auto& [name, key] : eval_privates_)
            if (name == n->str) {
                n->str = key;
                return;
            }
        fail("private name " + utf8(n->str) + " isn't declared by a class around it");
    }

    void privateName(Node* n) {
        n->str = u"#" + cur_.value;
        if (private_scopes_.empty()) outerPrivate(n);
        else private_scopes_.back().uses.push_back(n);
    }
    void declarePrivate(const Node* m, bool method) {
        if (eq(m->str, u"#constructor")) fail("a class can't have a private #constructor");
        const int what = (method && (m->flags & kGetter) ? 1 : method && (m->flags & kSetter) ? 2 : 8) | (m->flags & kStatic ? 4 : 0);
        auto [it, fresh] = private_scopes_.back().declared.try_emplace(m->str, what);
        if (fresh) return;
        // (A getter and a setter may share one, if both are static or neither is.)
        if ((it->second | what) & 8 || (it->second & what & 3) || ((it->second ^ what) & 4)) fail("private name " + utf8(m->str) + " is declared twice");
        it->second |= what;
    }
    std::vector<std::pair<std::u16string, std::u16string>> endPrivateScope() {
        static std::atomic<uint64_t> classes{0};
        PrivateScope scope = std::move(private_scopes_.back());
        private_scopes_.pop_back();
        std::u16string mark;
        for (Node* n : scope.uses) {
            if (scope.declared.contains(n->str)) {
                if (mark.empty()) mark = kPrivateMark + utf16(std::to_string(++classes));
                n->str = kPrivateMark + n->str + mark;
            } else if (!private_scopes_.empty()) {
                private_scopes_.back().uses.push_back(n);
            } else {
                outerPrivate(n);
            }
        }
        std::vector<std::pair<std::u16string, std::u16string>> for_eval;
        if (scope.eval)
            for (const auto& [name, what] : scope.declared) for_eval.emplace_back(name, kPrivateMark + name + mark);
        return for_eval;
    }

    // A property's name, into n->str (or n->a for a computed one).
    void propertyName(Node* n) {
        if (eat(u"[")) {
            n->flags |= kComputed;
            n->a = assignment();
            expect(u"]");
            return;
        }
        if (cur_.type == Tok::Identifier || cur_.type == Tok::Keyword || cur_.type == Tok::String) {
            n->str = cur_.value;
        } else if (cur_.type == Tok::PrivateName) {
            if (n->kind != N::Method) fail("a private name belongs in a class");
            privateName(n);
        } else if (cur_.type == Tok::Number) {
            n->str = Runtime::numberToString(cur_.number);
        } else {
            fail("expected a property name");
        }
        advance();
    }

    // ── Patterns ──

    Node* bindingTarget() {
        Depth guard(*this);
        const uint32_t line = cur_.line;
        if (cur_.type == Tok::Identifier || (cur_.type == Tok::Keyword && (eq(cur_.value, u"yield") || eq(cur_.value, u"await")))) {
            Node* n = p_.make(N::Identifier, line);
            n->str = cur_.value;
            checkName(n->str, true);
            advance();
            return n;
        }
        if (is(u"[")) {
            advance();
            Node* n = p_.make(N::ArrayPattern, line);
            while (!eat(u"]")) {
                if (is(u",")) {
                    advance();
                    n->kids.push_back(nullptr);
                    continue;
                }
                if (eat(u"...")) {
                    Node* r = p_.make(N::Rest, cur_.line);
                    r->a = bindingTarget();
                    n->kids.push_back(r);
                    expect(u"]");
                    break;
                }
                Node* t = bindingElement();
                n->kids.push_back(t);
                if (!is(u"]")) expect(u",");
            }
            return n;
        }
        if (is(u"{")) {
            advance();
            Node* n = p_.make(N::ObjectPattern, line);
            while (!eat(u"}")) {
                if (eat(u"...")) {
                    Node* r = p_.make(N::Rest, cur_.line);
                    r->a = bindingTarget();
                    n->kids.push_back(r);
                    expect(u"}");
                    break;
                }
                Node* prop = p_.make(N::PatternProperty, cur_.line);
                const bool plain_name = cur_.type == Tok::Identifier;
                propertyName(prop);
                if (eat(u":")) {
                    prop->b = bindingElement();
                } else {
                    if (!plain_name) fail("expected : in a destructuring pattern");
                    checkName(prop->str, true);
                    Node* id = p_.make(N::Identifier, prop->line);
                    id->str = prop->str;
                    prop->b = id;
                    if (eat(u"=")) {
                        Node* ap = p_.make(N::AssignPattern, prop->line);
                        ap->a = id;
                        ap->b = assignment();
                        nameAnonymous(ap->b, id);
                        prop->b = ap;
                    }
                }
                n->kids.push_back(prop);
                if (!is(u"}")) expect(u",");
            }
            return n;
        }
        fail("expected a name or a destructuring pattern");
    }

    Node* bindingElement() {
        Node* t = bindingTarget();
        if (eat(u"=")) {
            Node* ap = p_.make(N::AssignPattern, t->line);
            ap->a = t;
            ap->b = assignment();
            nameAnonymous(ap->b, t);
            return ap;
        }
        return t;
    }

    // An expression reinterpreted as an assignment target (the cover grammar).
    Node* toPattern(Node* e, bool binding) {
        if (!e) fail("invalid assignment target");
        switch (e->kind) {
            case N::Identifier:
                if (strict_ && (eq(e->str, u"eval") || eq(e->str, u"arguments"))) fail("can't assign to eval or arguments in strict code");
                return e;
            case N::Member:
                if (binding) fail("invalid destructuring target");
                if (e->flags & kOptional) fail("can't assign to an optional chain");
                return e;
            case N::Array: {
                if (e->flags & kParenthesized) fail("invalid assignment target");
                Node* p = p_.make(N::ArrayPattern, e->line);
                for (size_t i = 0; i < e->kids.size(); ++i) {
                    Node* k = e->kids[i];
                    if (!k || k->kind == N::Hole) {
                        p->kids.push_back(nullptr);
                    } else if (k->kind == N::Spread) {
                        if (i + 1 != e->kids.size() || (k->flags & kOptional)) fail("a rest element must be last");
                        if (k->a->kind == N::Assign) fail("a rest element can't have a default");
                        Node* r = p_.make(N::Rest, k->line);
                        r->a = toPattern(k->a, binding);
                        p->kids.push_back(r);
                    } else {
                        p->kids.push_back(toPattern(k, binding));
                    }
                }
                return p;
            }
            case N::Object: {
                if (e->flags & kParenthesized) fail("invalid assignment target");
                Node* p = p_.make(N::ObjectPattern, e->line);
                for (size_t i = 0; i < e->kids.size(); ++i) {
                    Node* prop = e->kids[i];
                    if (prop->flags & kSpreadProp) {
                        if (i + 1 != e->kids.size() || (prop->flags & kOptional)) fail("a rest property must be last");
                        Node* r = p_.make(N::Rest, prop->line);
                        r->a = toPattern(prop->b, binding);
                        p->kids.push_back(r);
                        continue;
                    }
                    if (prop->flags & (kGetter | kSetter | kMethodProp)) fail("invalid destructuring target");
                    Node* pp = p_.make(N::PatternProperty, prop->line);
                    pp->str = prop->str;
                    pp->a = prop->a;
                    pp->flags = prop->flags & kComputed;
                    pp->b = toPattern(prop->b, binding);
                    p->kids.push_back(pp);
                }
                return p;
            }
            case N::Assign:
                if (e->op != Op::None || (e->flags & kParenthesized)) fail("invalid destructuring target");
                {
                    Node* ap = p_.make(N::AssignPattern, e->line);
                    ap->a = toPattern(e->a, binding);
                    ap->b = e->b;
                    nameAnonymous(ap->b, ap->a);
                    return ap;
                }
            case N::AssignPattern: case N::ArrayPattern: case N::ObjectPattern:
                return e;   // converted already (a nested `{} = v` inside a literal)
            default:
                fail("invalid assignment target");
        }
    }

    // ── Expressions ──

    Node* expression() {
        Node* e = assignment();
        if (!is(u",")) return e;
        Node* seq = p_.make(N::Sequence, e->line);
        seq->kids.push_back(e);
        while (eat(u",")) seq->kids.push_back(assignment());
        return seq;
    }

    static Op assignOp(const std::u16string& v) {
        if (eq(v, u"=")) return Op::None;
        if (eq(v, u"+=")) return Op::Add;
        if (eq(v, u"-=")) return Op::Sub;
        if (eq(v, u"*=")) return Op::Mul;
        if (eq(v, u"/=")) return Op::Div;
        if (eq(v, u"%=")) return Op::Mod;
        if (eq(v, u"**=")) return Op::Exp;
        if (eq(v, u"<<=")) return Op::Shl;
        if (eq(v, u">>=")) return Op::Shr;
        if (eq(v, u">>>=")) return Op::UShr;
        if (eq(v, u"&=")) return Op::BitAnd;
        if (eq(v, u"|=")) return Op::BitOr;
        if (eq(v, u"^=")) return Op::BitXor;
        if (eq(v, u"&&=")) return Op::And;
        if (eq(v, u"||=")) return Op::Or;
        if (eq(v, u"?\?=")) return Op::Nullish;
        return Op::Eq;   // not an assignment
    }

    // Whether the "(" at cur_ can begin arrow parameters, by a look at the tokens after
    // it: false when it surely can't (something no parameter list has, straight inside
    // the parentheses, or no "=>" after the ")"), true when it may. Trying each "(" as
    // parameters, throwing when it wasn't, was a third of loading YouTube (C++ exceptions
    // unwinding the parser's stack). Leaves the lexer where it was.
    // (Past the first 256 tokens it scans on to the ")", noting which "(" inside are
    // surely not parameters either, so that each is looked at once: minified code's long
    // `(a=…,b=…,c=f(…))` groups were each tried as parameters, failing late, and the
    // groups inside them again for each try: theverge.com's ad script hung the browser.)
    bool mayBeArrowParams() {
        if (const auto it = not_arrow_.find(cur_.begin); it != not_arrow_.end()) return false;
        const size_t pos = lex_.pos();
        const uint32_t line = lex_.line();
        const std::string saved_error = lex_.error;
        constexpr int kLook = 256;
        constexpr int kScanMax = 4'000'000;
        int depth = 1;
        bool in_default = false;   // after a parameter's "=": any expression, up to its ","
        bool answer = true;        // (can't tell: may be)
        std::vector<int64_t> opens;   // the "(" (their offsets) and other brackets (-1) open inside
        int64_t closed = -1;          // a "(" inside just closed: is "=>" next?
        for (int n = 0; n < kScanMax; ++n) {
            const Token t = lex_.next(false);
            if (!lex_.error.empty() || t.type == Tok::Eof || t.type == Tok::Template || t.type == Tok::Regex) break;
            const std::u16string& v = t.value;
            const bool punct = t.type == Tok::Punct;
            if (closed >= 0) {
                if (!(punct && eq(v, u"=>") && !t.newline_before)) not_arrow_.insert(static_cast<uint32_t>(closed));
                closed = -1;
            }
            if (punct && eq(v, u"/")) break;   // division or a regex: lexed without knowing which
            if (punct && eq(v, u"/=")) break;
            if (n >= kLook) {
                // Only the brackets, now, to the ")".
                if (punct && (eq(v, u"(") || eq(v, u"[") || eq(v, u"{"))) {
                    ++depth;
                    opens.push_back(eq(v, u"(") ? static_cast<int64_t>(t.begin) : -1);
                } else if (punct && (eq(v, u")") || eq(v, u"]") || eq(v, u"}"))) {
                    if (--depth == 0) {
                        const Token after = lex_.next(false);
                        answer = lex_.error.empty() && after.type == Tok::Punct && eq(after.value, u"=>") && !after.newline_before;
                        break;
                    }
                    if (!opens.empty()) {
                        closed = opens.back();
                        opens.pop_back();
                    }
                }
                continue;
            }
            if (depth == 1 && !in_default) {
                // Straight inside: names, patterns, rest, defaults, commas.
                const bool ok = t.type == Tok::Identifier || (punct && (eq(v, u",") || eq(v, u"...") || eq(v, u"[") || eq(v, u"{") || eq(v, u"=") || eq(v, u")")));
                if (!ok) {
                    answer = false;
                    break;
                }
            }
            if (punct && (eq(v, u"(") || eq(v, u"[") || eq(v, u"{"))) {
                ++depth;
                opens.push_back(eq(v, u"(") ? static_cast<int64_t>(t.begin) : -1);
            } else if (punct && (eq(v, u")") || eq(v, u"]") || eq(v, u"}"))) {
                if (--depth == 0) {
                    const Token after = lex_.next(false);
                    answer = lex_.error.empty() && after.type == Tok::Punct && eq(after.value, u"=>") && !after.newline_before;
                    break;
                }
                if (!opens.empty()) {
                    closed = opens.back();
                    opens.pop_back();
                }
            } else if (depth == 1 && punct && eq(v, u"=")) {
                in_default = true;
            } else if (depth == 1 && punct && eq(v, u",")) {
                in_default = false;
            }
        }
        lex_.reset(pos, line);
        lex_.error = saved_error;
        return answer;
    }

    // Tries `(params) =>` at the current "(": the arrow, or null with nothing consumed.
    Node* tryArrowParams(bool is_async, uint32_t begin) {
        // Each "(" is tried once. One inside another's default (`(a = (b = (c = x / 2)))`,
        // as minified code has) was tried in the outer's try and again after it failed:
        // twice the work a level, and an ad's script thirty deep took gigabytes.
        // (What a name may be differs by where we are, so where is part of it.)
        const uint64_t tried = static_cast<uint64_t>(cur_.begin) << 8 | (is_async ? 1u : 0u) | (fn_->is_async ? 2u : 0u) |
                               (fn_->is_generator ? 4u : 0u) | (strict_ ? 8u : 0u) | (static_await_ ? 16u : 0u) |
                               (static_block_ ? 32u : 0u) | (in_params_ ? 64u : 0u) | (no_in_ ? 128u : 0u);
        if (failed_arrows_.count(tried)) return nullptr;
        if (!mayBeArrowParams()) return nullptr;
        const size_t had_nodes = p_.making->size(), had_functions = p_.functions.size(), had_scopes = lexical_.size();
        const bool saved_strict = strict_;
        const size_t saved_base = base_lexical_depth_, saved_stop = var_stop_;
        const int saved_may_go = may_go_;
        const size_t pos = lex_.pos();
        const uint32_t line = lex_.line();
        const Token saved = cur_;
        const uint32_t saved_end = prev_end_;
        const bool saved_started = started_;
        const size_t saved_scopes = private_scopes_.size(), saved_uses = saved_scopes ? private_scopes_.back().uses.size() : 0;
        FunctionInfo* fn = newFunction();
        fn->arrow = true;
        fn->is_async = is_async;
        FunctionInfo* outer = fn_;
        try {
            fn_ = fn;
            fn->strict = strict_;
            advance();   // (
            const bool saved_params = in_params_;
            in_params_ = true;
            try {
                formalParameters(fn, u")");
            } catch (...) {
                in_params_ = saved_params;
                throw;
            }
            in_params_ = saved_params;
            expect(u")");
            if (!is(u"=>") || cur_.newline_before) throw ParseError{"not an arrow", 0};
        } catch (const ParseError&) {
            fn_ = outer;
            lex_.reset(pos, line);
            lex_.error.clear();
            cur_ = saved;
            prev_end_ = saved_end;
            started_ = saved_started;
            private_scopes_.resize(saved_scopes);
            if (saved_scopes) private_scopes_.back().uses.resize(saved_uses);
            // What it made goes: nothing has it. (The names known by a function's address
            // too: the next one made will be there.)
            strict_ = saved_strict;
            base_lexical_depth_ = saved_base;
            var_stop_ = saved_stop;
            may_go_ = saved_may_go;
            lexical_.resize(had_scopes);
            scope_vars_.resize(had_scopes);
            while (p_.functions.size() > had_functions) {
                var_sets_.erase(&p_.functions.back());
                p_.functions.pop_back();
            }
            p_.making->popTo(had_nodes);
            failed_arrows_.insert(tried);
            return nullptr;
        }
        fn_ = outer;
        return arrowBody(fn, begin);
    }

    Node* arrowBody(FunctionInfo* fn, uint32_t begin) {
        Node* n = p_.make(N::Arrow, cur_.line);
        expect(u"=>");
        FunctionContext context(*this, true, false, false);
        FunctionInfo* outer = fn_;
        const bool outer_strict = strict_;
        const size_t outer_base = base_lexical_depth_;
        // A static block's "no await as a name" reaches an arrow's parameters, not its body.
        const bool outer_await = static_await_;
        if (outer_await)
            for (Node* p : fn->params) {
                std::vector<std::u16string> names;
                boundNames(p, names);
                for (const auto& name : names) checkName(name, true);
            }
        static_await_ = false;
        fn_ = fn;
        auto params_scope = std::make_shared<std::vector<std::u16string>>();
        pushScope(params_scope.get());
        base_lexical_depth_ = lexical_.size();
        if (is(u"{")) {
            functionBody(fn, calledAtOnce(begin) ? Keep::Yes : Keep::IfUsed);
        } else {
            fn->expression_body = true;
            const bool saved_in = no_in_;
            fn->body = assignment();
            no_in_ = saved_in;
            checkParams(fn);
        }
        static_await_ = outer_await;
        popScope();
        base_lexical_depth_ = outer_base;
        fn_ = outer;
        strict_ = outer_strict;
        // An arrow's `arguments` and `this` are its enclosing function's.
        if (fn->uses_arguments) outer->uses_arguments = true;
        fn->source = src_.substr(begin, prev_end_ - begin);
        n->fn = fn;
        return n;
    }

    Node* assignment() {
        Depth guard(*this);
        const uint32_t line = cur_.line;
        const uint32_t begin = cur_.begin;
        // Arrows: `x =>`, `(…) =>`, `async x =>`, `async (…) =>`.
        if (cur_.type == Tok::Identifier || (cur_.type == Tok::Keyword && (eq(cur_.value, u"yield") || eq(cur_.value, u"await")))) {
            // (The token after only when it may matter: read again after it, it's work
            // for every name there is.)
            const char16_t next = lex_.nextChar();
            const Token t = next == u'=' || next == u'/' || isIdent(u"async") ? peek() : Token();
            if (t.type == Tok::Punct && eq(t.value, u"=>") && !t.newline_before) {
                FunctionInfo* fn = newFunction();
                fn->arrow = true;
                fn->strict = strict_;
                Node* id = p_.make(N::Identifier, line);
                id->str = cur_.value;
                fn->params.push_back(id);
                fn->length = 1;
                advance();
                return arrowBody(fn, begin);
            }
            if (isIdent(u"async") && !t.newline_before) {
                if (t.type == Tok::Identifier) {
                    advance();
                    FunctionInfo* fn = newFunction();
                    fn->arrow = true;
                    fn->is_async = true;
                    fn->strict = strict_;
                    Node* id = p_.make(N::Identifier, cur_.line);
                    id->str = cur_.value;
                    fn->params.push_back(id);
                    fn->length = 1;
                    advance();
                    if (!is(u"=>")) fail("expected =>");
                    return arrowBody(fn, begin);
                }
                if (t.type == Tok::Punct && eq(t.value, u"(")) {
                    const size_t pos = lex_.pos();
                    const uint32_t lline = lex_.line();
                    const Token saved = cur_;
                    const uint32_t saved_end = prev_end_;
                    advance();
                    if (Node* arrow = tryArrowParams(true, begin)) return arrow;
                    lex_.reset(pos, lline);
                    cur_ = saved;
                    prev_end_ = saved_end;
                }
            }
        }
        if (is(u"(")) {
            if (Node* arrow = tryArrowParams(false, begin)) return arrow;
        }
        if ((cur_.type == Tok::Identifier && eq(cur_.value, u"yield")) && fn_->is_generator) {
            if (cur_.escaped) fail("yield can't be written with escapes");
            if (in_params_) fail("yield isn't allowed in parameters");
            Node* y = p_.make(N::Yield, line);
            advance();
            if (eat(u"*")) y->flags |= kSpreadProp;
            if (!cur_.newline_before && !is(u")") && !is(u"]") && !is(u"}") && !is(u",") && !is(u";") && !is(u":") && cur_.type != Tok::Eof)
                y->a = assignment();
            return y;
        }
        Node* left = conditional();
        if (cur_.type == Tok::Punct) {
            const Op op = assignOp(cur_.value);
            if (op != Op::Eq) {
                Node* n = p_.make(N::Assign, line);
                n->op = op;
                if (op == Op::None && (left->kind == N::Array || left->kind == N::Object)) n->a = toPattern(left, false);
                else if (left->kind == N::Identifier || left->kind == N::Member) n->a = toPattern(left, false);
                else fail("invalid assignment target");
                advance();
                n->b = assignment();
                if (op == Op::None) nameAnonymous(n->b, n->a);
                return n;
            }
        }
        return left;
    }

    Node* conditional() {
        Node* test = binary(0);
        if (!is(u"?")) return test;
        Node* n = p_.make(N::Conditional, test->line);
        advance();
        n->a = test;
        const bool saved = no_in_;
        no_in_ = false;
        n->b = assignment();
        no_in_ = saved;
        expect(u":");
        n->c = assignment();
        return n;
    }

    // Binary operators by precedence (higher binds tighter).
    int precedence(Op& op, N& kind) const {
        kind = N::Binary;
        if (cur_.type == Tok::Keyword) {
            if (eq(cur_.value, u"instanceof")) { op = Op::InstanceOf; return 10; }
            if (eq(cur_.value, u"in") && !no_in_) { op = Op::In; return 10; }
            return -1;
        }
        if (cur_.type != Tok::Punct) return -1;
        const std::u16string& v = cur_.value;
        switch (v[0]) {   // (what mostly ends an expression)
            case u')': case u',': case u';': case u'}': case u']': case u':': return -1;
            default: break;
        }
        if (eq(v, u"??")) { op = Op::Nullish; kind = N::Logical; return 1; }
        if (eq(v, u"||")) { op = Op::Or; kind = N::Logical; return 2; }
        if (eq(v, u"&&")) { op = Op::And; kind = N::Logical; return 3; }
        if (eq(v, u"|")) { op = Op::BitOr; return 4; }
        if (eq(v, u"^")) { op = Op::BitXor; return 5; }
        if (eq(v, u"&")) { op = Op::BitAnd; return 6; }
        if (eq(v, u"==")) { op = Op::Eq; return 7; }
        if (eq(v, u"!=")) { op = Op::Ne; return 7; }
        if (eq(v, u"===")) { op = Op::StrictEq; return 7; }
        if (eq(v, u"!==")) { op = Op::StrictNe; return 7; }
        if (eq(v, u"<")) { op = Op::Lt; return 10; }
        if (eq(v, u">")) { op = Op::Gt; return 10; }
        if (eq(v, u"<=")) { op = Op::Le; return 10; }
        if (eq(v, u">=")) { op = Op::Ge; return 10; }
        if (eq(v, u"<<")) { op = Op::Shl; return 11; }
        if (eq(v, u">>")) { op = Op::Shr; return 11; }
        if (eq(v, u">>>")) { op = Op::UShr; return 11; }
        if (eq(v, u"+")) { op = Op::Add; return 12; }
        if (eq(v, u"-")) { op = Op::Sub; return 12; }
        if (eq(v, u"*")) { op = Op::Mul; return 13; }
        if (eq(v, u"/")) { op = Op::Div; return 13; }
        if (eq(v, u"%")) { op = Op::Mod; return 13; }
        if (eq(v, u"**")) { op = Op::Exp; return 14; }
        return -1;
    }

    Node* binary(int min_prec) {
        Depth guard(*this);
        Node* left = unary();
        while (true) {
            Op op;
            N kind;
            const int prec = precedence(op, kind);
            if (prec < 0 || prec < min_prec) break;
            if (op == Op::Exp && left->kind == N::Unary && !(left->flags & kParenthesized)) fail("parenthesize a unary operand of **");
            const uint32_t line = cur_.line;
            advance();
            // ** is right-associative; the rest left.
            Node* right = binary(op == Op::Exp ? prec : prec + 1);
            // ?? doesn't mix with && or || without parentheses.
            if (kind == N::Logical) {
                const auto mixes = [&](Node* side) {
                    return side->kind == N::Logical && !(side->flags & kParenthesized) && ((op == Op::Nullish) != (side->op == Op::Nullish));
                };
                if (mixes(left) || mixes(right)) fail("?? can't be mixed with && or || without parentheses");
            }
            Node* n = p_.make(kind, line);
            n->op = op;
            n->a = left;
            n->b = right;
            left = n;
        }
        return left;
    }

    Node* unary() {
        Depth guard(*this);
        const uint32_t line = cur_.line;
        Op op = Op::None;
        if (cur_.type == Tok::Punct) {
            const std::u16string& v = cur_.value;
            if (eq(v, u"!")) op = Op::Not;
            else if (eq(v, u"-")) op = Op::Neg;
            else if (eq(v, u"+")) op = Op::Plus;
            else if (eq(v, u"~")) op = Op::BitNot;
            else if (eq(v, u"++") || eq(v, u"--")) {
                const Op u = eq(v, u"++") ? Op::Inc : Op::Dec;
                advance();
                Node* n = p_.make(N::Update, line);
                n->op = u;
                n->flags = kPrefix;
                n->a = unary();
                if (n->a->kind != N::Identifier && n->a->kind != N::Member) fail("invalid operand for ++ or --");
                toPattern(n->a, false);
                return n;
            }
        } else if (cur_.type == Tok::Keyword) {
            if (eq(cur_.value, u"typeof")) op = Op::TypeOf;
            else if (eq(cur_.value, u"void")) op = Op::Void;
            else if (eq(cur_.value, u"delete")) op = Op::Delete;
        } else if (cur_.type == Tok::Identifier && eq(cur_.value, u"await") && fn_->is_async) {
            if (cur_.escaped) fail("await can't be written with escapes");
            if (in_params_) fail("await isn't allowed in parameters");
            advance();
            Node* n = p_.make(N::Await, line);
            n->a = unary();
            return n;
        }
        if (op != Op::None) {
            advance();
            Node* n = p_.make(N::Unary, line);
            n->op = op;
            n->a = unary();
            if (op == Op::Delete && strict_ && n->a->kind == N::Identifier) fail("can't delete a name in strict code");
            if (op == Op::Delete) {
                const Node* of = n->a->kind == N::OptionalChain ? n->a->a : n->a;
                if (of->kind == N::Member && !(of->flags & kComputed) && !of->str.empty() && of->str[0] == u'#') fail("private members can't be deleted");
            }
            return n;
        }
        Node* e = leftHandSide();
        // Postfix ++ and --, on the same line.
        if (cur_.type == Tok::Punct && (eq(cur_.value, u"++") || eq(cur_.value, u"--")) && !cur_.newline_before) {
            if (e->kind != N::Identifier && e->kind != N::Member) fail("invalid operand for ++ or --");
            toPattern(e, false);
            Node* n = p_.make(N::Update, line);
            n->op = eq(cur_.value, u"++") ? Op::Inc : Op::Dec;
            n->a = e;
            advance();
            return n;
        }
        return e;
    }

    std::vector<Node*> arguments() {
        InAllowed in(*this);
        std::vector<Node*> args;
        expect(u"(");
        while (!is(u")")) {
            if (eat(u"...")) {
                Node* s = p_.make(N::Spread, cur_.line);
                s->a = assignment();
                args.push_back(s);
            } else {
                args.push_back(assignment());
            }
            if (!is(u")")) expect(u",");
        }
        advance();
        return args;
    }

    Node* leftHandSide() {
        Depth guard(*this);
        const uint32_t line = cur_.line;
        Node* e;
        if (isKw(u"new")) {
            advance();
            if (eat(u".")) {
                if (!isIdent(u"target")) fail("expected new.target");
                if (non_arrow_depth_ == 0) fail("new.target is only valid in functions");
                advance();
                e = p_.make(N::NewTarget, line);
            } else {
                Node* callee = memberOnly();
                Node* n = p_.make(N::New, line);
                n->a = callee;
                if (is(u"(")) n->kids = arguments();
                e = n;
            }
        } else if (isKw(u"super")) {
            advance();
            e = p_.make(N::Super, line);
            if (!is(u"(") && !is(u".") && !is(u"[")) fail("super must be called or have a property read");
            if (is(u"(") ? !super_call_ok_ : !super_property_ok_) fail("super isn't allowed here");
        } else if (isKw(u"import")) {
            advance();
            if (eat(u".")) {
                if (!isIdent(u"meta")) fail("expected import.meta");
                if (!p_.module) fail("import.meta is only valid in a module");
                advance();
                e = p_.make(N::ImportMeta, line);
            } else {
                expect(u"(");
                e = p_.make(N::ImportCall, line);
                e->a = assignment();
                if (eat(u",") && !is(u")")) {
                    e->b = assignment();   // options ({with: …}): read, not used
                    eat(u",");
                }
                expect(u")");
            }
        } else {
            e = primary();
        }
        return callTail(e, true);
    }

    // `new X.y(...)`: member accesses, no calls.
    Node* memberOnly() {
        Node* e;
        if (isKw(u"new")) {
            const uint32_t line = cur_.line;
            advance();
            if (eat(u".")) {
                if (!isIdent(u"target")) fail("expected new.target");
                if (non_arrow_depth_ == 0) fail("new.target is only valid in functions");
                advance();
                e = p_.make(N::NewTarget, line);
            } else {
                Node* n = p_.make(N::New, line);
                n->a = memberOnly();
                if (is(u"(")) n->kids = arguments();
                e = n;
            }
        } else if (isKw(u"super")) {
            e = p_.make(N::Super, cur_.line);
            advance();
            if (!super_property_ok_) fail("super isn't allowed here");
        } else {
            e = primary();
        }
        return callTail(e, false);
    }

    Node* callTail(Node* e, bool calls) {
        bool optional_chain = false;
        while (true) {
            const uint32_t line = cur_.line;
            if (is(u".")) {
                advance();
                Node* m = p_.make(N::Member, line);
                m->a = e;
                if (cur_.type == Tok::PrivateName && e->kind == N::Super) fail("super has no private members");
                if (cur_.type == Tok::PrivateName) privateName(m);
                else if (cur_.type == Tok::Identifier || cur_.type == Tok::Keyword) m->str = cur_.value;
                else fail("expected a property name after .");
                // A function reading its own `name.arguments` (old cookie helpers do):
                // its calls make an arguments object, and give it that while they run.
                if (eq(m->str, u"arguments") && e->kind == N::Identifier && fn_ && !fn_->arrow && !fn_->name.empty() && e->str == fn_->name) {
                    fn_->own_arguments = true;
                    fn_->uses_arguments = true;
                }
                advance();
                e = m;
            } else if (is(u"?.")) {
                if (!calls) fail("optional chaining isn't allowed in new");
                advance();
                optional_chain = true;
                if (is(u"(")) {
                    Node* c = p_.make(N::Call, line);
                    c->a = e;
                    c->flags |= kOptional;
                    c->kids = arguments();
                    e = c;
                } else if (eat(u"[")) {
                    Node* m = p_.make(N::Member, line);
                    m->a = e;
                    m->flags |= kComputed | kOptional;
                    m->b = expression();
                    expect(u"]");
                    e = m;
                } else {
                    Node* m = p_.make(N::Member, line);
                    m->a = e;
                    m->flags |= kOptional;
                    if (cur_.type == Tok::Identifier || cur_.type == Tok::Keyword) m->str = cur_.value;
                    else if (cur_.type == Tok::PrivateName) privateName(m);
                    else fail("expected a property name after ?.");
                    advance();
                    e = m;
                }
            } else if (is(u"[")) {
                advance();
                Node* m = p_.make(N::Member, line);
                m->a = e;
                m->flags |= kComputed;
                const bool saved = no_in_;
                no_in_ = false;
                m->b = expression();
                no_in_ = saved;
                expect(u"]");
                e = m;
            } else if (calls && is(u"(")) {
                Node* c = p_.make(N::Call, line);
                c->a = e;
                c->kids = arguments();
                e = c;
            } else if (cur_.type == Tok::Template) {
                if (optional_chain) fail("a tagged template can't follow an optional chain");
                Node* t = p_.make(N::TaggedTemplate, line);
                t->a = e;
                t->b = templateLiteral(true);
                e = t;
            } else {
                break;
            }
        }
        if (optional_chain) {
            Node* wrap = p_.make(N::OptionalChain, e->line);
            wrap->a = e;
            return wrap;
        }
        return e;
    }

    Node* templateLiteral(bool tagged) {
        Node* n = p_.make(N::Template, cur_.line);
        if (tagged) n->flags |= kTagged;
        while (true) {
            if (cur_.type != Tok::Template) fail("unterminated template");
            if (!cur_.cooked_ok && !tagged) fail("invalid escape in template");
            Node* part = p_.make(N::String, cur_.line);
            part->str = cur_.value;
            part->str2 = cur_.raw;
            if (!cur_.cooked_ok) part->flags |= kOptional;   // cooked is undefined
            n->kids.push_back(part);
            if (cur_.template_tail) {
                advance();
                // Nothing filled in: a string like any other (some bundlers write them all so,
                // 11st.co.kr's: each was put together anew whenever it came to it).
                if (!tagged && n->kids.size() == 1) {
                    part->str2 = std::u16string();
                    return part;
                }
                break;
            }
            advance();
            n->kids.push_back(expression());
            if (!is(u"}")) fail("expected } in template");
            cur_ = lex_.templatePart();
            if (cur_.type == Tok::Eof && !lex_.error.empty()) fail(lex_.error);
        }
        return n;
    }

    Node* primary() {
        Depth guard(*this);
        const uint32_t line = cur_.line;
        const uint32_t begin = cur_.begin;
        switch (cur_.type) {
            case Tok::Number: {
                if (cur_.legacy_octal && strict_) fail("octal literals aren't allowed in strict code");
                if (cur_.bigint) {
                    Node* n = p_.make(N::BigInt, line);
                    n->str = cur_.value;
                    advance();
                    return n;
                }
                Node* n = p_.make(N::Number, line);
                n->number = cur_.number;
                advance();
                return n;
            }
            case Tok::String: {
                Node* n = p_.make(N::String, line);
                n->str = cur_.value;
                advance();
                return n;
            }
            case Tok::Template:
                return templateLiteral(false);
            case Tok::Regex: {
                // A bad pattern is an early error: the script doesn't run at all.
                const auto flags = regex::parseFlags(cur_.raw);
                if (!flags) fail("invalid regular expression flags");
                std::string why;
                if (!regex::compile(cur_.value, *flags, why)) fail("invalid regular expression: " + why);
                Node* n = p_.make(N::Regex, line);
                n->str = cur_.value;
                n->str2 = cur_.raw;
                advance();
                return n;
            }
            case Tok::Identifier: {
                if (!private_scopes_.empty() && eq(cur_.value, u"eval"))
                    for (PrivateScope& s : private_scopes_) s.eval = true;
                if (isIdent(u"async") && peekIsFunctionAfterAsync()) return functionExpression();
                checkName(cur_.value, false);
                Node* n = p_.make(N::Identifier, line);
                n->str = cur_.value;
                if (eq(n->str, u"arguments")) markArguments();
                if (eq(n->str, u"eval")) fn_->scope_escapes = true;   // a direct eval can declare and capture
                advance();
                return n;
            }
            case Tok::Keyword: {
                const std::u16string& k = cur_.value;
                if (eq(k, u"this")) {
                    advance();
                    return p_.make(N::This, line);
                }
                if (eq(k, u"null")) {
                    advance();
                    return p_.make(N::Null, line);
                }
                if (eq(k, u"true") || eq(k, u"false")) {
                    Node* n = p_.make(N::Boolean, line);
                    n->flags = eq(k, u"true");
                    advance();
                    return n;
                }
                if (eq(k, u"function")) return functionExpression();
                if (eq(k, u"class")) {
                    advance();
                    Node* n = p_.make(N::ClassExpr, line);
                    if (cur_.type == Tok::Identifier) {
                        n->str = cur_.value;
                        const bool saved = strict_;
                        strict_ = true;   // a class's name is in its strict code
                        checkName(n->str, true);
                        strict_ = saved;
                        advance();
                    }
                    classTail(n, begin);
                    return n;
                }
                break;
            }
            case Tok::PrivateName: {
                // `#x in obj`
                Node* n = p_.make(N::String, line);
                privateName(n);
                advance();
                if (!isKw(u"in")) fail("a private name on its own is for `in`");
                return n;
            }
            case Tok::Punct: {
                if (is(u"(")) {
                    advance();
                    const bool saved = no_in_;
                    no_in_ = false;
                    Node* e = expression();
                    no_in_ = saved;
                    expect(u")");
                    e->flags |= kParenthesized;
                    return e;
                }
                if (is(u"[")) return arrayLiteral();
                if (is(u"{")) return objectLiteral();
                break;
            }
            default:
                break;
        }
        if (cur_.type == Tok::Eof) fail("unexpected end of script");
        fail("unexpected '" + utf8(cur_.value) + "'");
    }

    void markArguments() {
        if (static_block_) fail("arguments isn't allowed in a class static block");
        // The nearest function that isn't an arrow owns `arguments`.
        fn_->uses_arguments = true;
    }

    Node* functionExpression() {
        const uint32_t line = cur_.line;
        const uint32_t begin = cur_.begin;
        bool is_async = false;
        if (isIdent(u"async")) {
            is_async = true;
            advance();
        }
        advance();   // function
        const bool generator = eat(u"*");
        Node* n = p_.make(N::FunctionExpr, line);
        if (cur_.type == Tok::Identifier || (cur_.type == Tok::Keyword && (eq(cur_.value, u"yield") || eq(cur_.value, u"await")))) {
            // An expression's own name follows its own rules for yield and await.
            if (generator && eq(cur_.value, u"yield")) fail("yield can't name a generator expression");
            if (is_async && eq(cur_.value, u"await")) fail("await can't name an async function expression");
            if (eq(cur_.value, u"yield") && strict_) fail("yield can't be a name here");
            if (strict_ && (eq(cur_.value, u"eval") || eq(cur_.value, u"arguments") || strictReserved(cur_.value))) fail("'" + utf8(cur_.value) + "' can't be a name here");
            if (eq(cur_.value, u"await") && p_.module) fail("await can't be a name here");
            n->str = cur_.value;
            advance();
        }
        n->fn = functionRest(n->str, false, false, begin, is_async, generator);
        return n;
    }

    Node* arrayLiteral() {
        InAllowed in(*this);
        Node* n = p_.make(N::Array, cur_.line);
        advance();
        while (!eat(u"]")) {
            if (is(u",")) {
                advance();
                n->kids.push_back(p_.make(N::Hole, cur_.line));
                continue;
            }
            if (eat(u"...")) {
                Node* s = p_.make(N::Spread, cur_.line);
                s->a = assignment();
                n->kids.push_back(s);
                if (is(u",")) s->flags |= kOptional;   // a comma after: not a rest element
            } else {
                n->kids.push_back(assignment());
            }
            if (!is(u"]")) expect(u",");
        }
        return n;
    }

    Node* objectLiteral() {
        InAllowed in(*this);
        Node* n = p_.make(N::Object, cur_.line);
        advance();
        while (!eat(u"}")) {
            Node* prop = p_.make(N::Property, cur_.line);
            const uint32_t pbegin = cur_.begin;
            if (eat(u"...")) {
                prop->flags |= kSpreadProp;
                prop->b = assignment();
                n->kids.push_back(prop);
                if (is(u",")) prop->flags |= kOptional;
                if (!is(u"}")) expect(u",");
                continue;
            }
            bool is_async = false, generator = false;
            if (isIdent(u"async")) {
                const Token t = peek();
                if (!(t.type == Tok::Punct && (eq(t.value, u"(") || eq(t.value, u":") || eq(t.value, u",") || eq(t.value, u"}") || eq(t.value, u"="))) && !t.newline_before) {
                    is_async = true;
                    advance();
                }
            }
            if (eat(u"*")) generator = true;
            if ((isIdent(u"get") || isIdent(u"set")) && !is_async && !generator) {
                const Token t = peek();
                if (!(t.type == Tok::Punct && (eq(t.value, u"(") || eq(t.value, u":") || eq(t.value, u",") || eq(t.value, u"}") || eq(t.value, u"=")))) {
                    prop->flags |= isIdent(u"get") ? kGetter : kSetter;
                    advance();
                }
            }
            const bool plain_name = cur_.type == Tok::Identifier || (cur_.type == Tok::Keyword && (eq(cur_.value, u"yield") || eq(cur_.value, u"await")));
            propertyName(prop);
            if (is(u"(")) {
                prop->flags |= kMethodProp;
                prop->fn = functionRest(prop->str, true, false, pbegin, is_async, generator);
                prop->fn->is_async = is_async;
                prop->fn->is_generator = generator;
                Node* f = p_.make(N::FunctionExpr, prop->line);
                f->fn = prop->fn;
                prop->b = f;
            } else if (prop->flags & (kGetter | kSetter)) {
                fail("a getter or setter needs ()");
            } else if (eat(u":")) {
                prop->b = assignment();
                if (!(prop->flags & kComputed)) {
                    Node* target = p_.make(N::Identifier, prop->line);
                    target->str = prop->str;
                    nameAnonymous(prop->b, target);
                }
            } else if (plain_name && !(prop->flags & kComputed)) {
                // Shorthand `{a}`, or `{a = 1}` that only a pattern may have.
                prop->flags |= kShorthand;
                checkName(prop->str, false);
                Node* id = p_.make(N::Identifier, prop->line);
                id->str = prop->str;
                if (eq(id->str, u"arguments")) markArguments();
                if (is(u"=")) {
                    advance();
                    Node* as = p_.make(N::Assign, prop->line);
                    as->a = id;
                    as->b = assignment();
                    prop->b = as;
                    cover_init_ = true;
                } else {
                    prop->b = id;
                }
            } else {
                fail("expected : after a property name");
            }
            n->kids.push_back(prop);
            if (!is(u"}")) expect(u",");
        }
        return n;
    }

    std::u16string_view src_;
    Lexer lex_;
    Program& p_;
    Token cur_;
    bool started_ = false;
    uint32_t prev_end_ = 0;
    uint32_t prev_line_ = 1;
    bool strict_;
    bool no_in_ = false;
    bool in_function_ = false;
    bool cover_init_ = false;
    int depth_ = 0;
    int deepest_ = 0;                  // the most depth_ has been, in the function being read
    static constexpr int kLazyNesting = 150;
    bool lazy_ok_ = true;
    size_t stop_at_ = std::numeric_limits<size_t>::max();   // a helper's: see oneFunction
    std::vector<std::u16string> around_;
    int may_go_ = 0;                   // functions around here that may be let go once read
    FunctionInfo* fn_ = nullptr;
    std::vector<std::vector<std::u16string>*> lexical_;
    std::unordered_map<const std::vector<std::u16string>*, std::pair<size_t, std::unordered_set<std::u16string>>> lexical_sets_;
    std::unordered_map<const FunctionInfo*, std::unordered_set<std::u16string>> var_sets_;
    size_t base_lexical_depth_ = 1;
    std::vector<std::u16string> import_names_;
    // Early errors' bookkeeping.
    bool top_item_ = false;            // the statement now is a module's top-level item
    bool loop_body_next_ = false;      // the statement now is a loop's body
    bool regex_next_ = false;          // the next token is lexed as if after an operator
    bool static_block_ = false;        // in a class static block, arrows in it too: no arguments
    bool static_await_ = false;        // ...and not in an arrow's body: no await as a name
    FunctionInfo* static_block_fn_ = nullptr;   // that block's own function: return isn't allowed in it
    bool in_params_ = false;           // in a function's parameters (no yield or await expressions)
    std::unordered_set<uint32_t> not_arrow_;   // "("s (their offsets) no "=>" follows (mayBeArrowParams)
    std::unordered_set<uint64_t> failed_arrows_;   // "("s tried as arrow parameters, with where they were (tryArrowParams)
    int loop_depth_ = 0;
    int breakable_depth_ = 0;
    std::vector<std::u16string> labels_;
    bool super_property_ok_ = false;   // in a method (or an arrow in one)
    bool super_call_ok_ = false;       // in a derived class's constructor
    bool derived_ctor_next_ = false;
    bool ctor_next_ = false;           // the function now is a class's constructor
    int non_arrow_depth_ = 0;          // functions that aren't arrows: new.target is allowed
    size_t var_stop_ = 0;              // the lexical scope a var declaration hoists to
    std::vector<std::vector<std::u16string>> scope_vars_;   // per scope in lexical_: var names hoisted through it
};

}  // namespace

void readBody(FunctionInfo* fn) {
    const std::unique_ptr<LazyBody> at = std::move(fn->lazy);
    Program& prog = *at->program;
    Parser parser(prog.text, prog, fn->strict);
    try {
        parser.bodyAgain(fn, *at);
    } catch (const ParseError& e) {
        // (It was read before without one: a fault of ours. An empty body beats a crash.)
        std::fprintf(stderr, "[js] a function can't be read again: %s (line %u)\n", e.message.c_str(), e.line);
        fn->own = std::make_unique<NodeArena>();
        fn->body = fn->own->make(N::Block);
        fn->body->line = at->line;
        fn->function_decls.clear();
    }
}

namespace {
// Reads a long script's functions on several threads, before it's read from its start: each
// takes a part of the text, and reads what looks like a function there (`function (`) as if
// by itself. What it found goes in Program::passed, by where the body starts, and only
// counts if the reading from the start comes to a function's body just there, in the same
// surroundings (passOver): one that was in a string, or is strict by what's around it, is
// never asked for. (youtube.com's main script, 9.8 million characters in 32,000 functions,
// took 0.5 s on one thread, while its page waited.)
void readAlongside(Program& prog, bool strict, unsigned threads) {
    constexpr size_t kPart = 128u << 10, kLongest = 512u << 10;
    const std::u16string_view text = prog.text;
    // (Strict from its first line: most of its functions are then too.)
    strict = strict || prog.module || text.substr(0, 13) == u"\"use strict\";" || text.substr(0, 13) == u"'use strict';";
    std::atomic<size_t> next{0};
    std::mutex mutex;
    const auto work = [&]() noexcept {
        try {
            Program mine;
            mine.text = text;
            mine.module = prog.module;
            std::unique_ptr<Parser> parser;
            const auto one = [&](size_t at, size_t stop) -> size_t {
                try {
                    if (!parser) {
                        parser = std::make_unique<Parser>(text, mine, strict);
                        if (mine.module) parser->setModule();
                    }
                    return parser->oneFunction(at, stop);
                } catch (const ParseError&) {
                    parser.reset();   // (left in the middle of things)
                    return 0;
                }
            };
            for (size_t part; (part = next.fetch_add(kPart)) < text.size();) {
                const size_t end = std::min(part + kPart, text.size());
                for (size_t at = part; at < end;) {
                    at = text.find(u"function", at);
                    if (at == text.npos || at >= end) break;
                    const char16_t before = at > 0 ? text[at - 1] : u'\0', after = at + 8 < text.size() ? text[at + 8] : u'\0';
                    // (One called where it's written is kept whole: what's in it is looked through.)
                    const bool is_one = (after == u'(' || after == u' ' || after == u'*') && before != u'.' && !isIdPart(before) && !Parser::calledAtOnce(text, at);
                    const size_t ended = is_one ? one(at, at + kLongest) : 0;
                    at = ended > at ? ended : at + 8;
                }
            }
            parser.reset();
            const std::lock_guard<std::mutex> lock(mutex);
            prog.passed.merge(mine.passed);
            prog.kept_names.merge(mine.kept_names);   // (the names themselves stay where they are)
        } catch (...) {   // (out of memory: it's read without)
        }
    };
    std::vector<std::thread> others;
    try {
        for (unsigned i = 0; i < threads; ++i) others.emplace_back(work);
    } catch (const std::system_error&) {   // (as many as there are)
    }
    work();
    for (std::thread& t : others) t.join();
}
}  // namespace

std::unique_ptr<Program> parse(std::u16string_view source, std::string& error, bool strict, bool module, const EvalContext* eval, unsigned helpers) {
    auto prog = std::make_unique<Program>();
    prog->module = module;
    prog->own_text.assign(source);
    prog->text = prog->own_text;
    if (helpers && !eval) readAlongside(*prog, strict, helpers);
    Parser parser(prog->text, *prog, strict);
    if (module) parser.setModule();
    if (eval) {
        parser.setEvalContext(*eval);
        if (!eval->privates.empty()) parser.neverLazy();   // (they're not known when it's read again)
    }
    // Where each line starts, for the columns errors report.
    prog->line_starts.push_back(0);
    for (size_t i = 0; i < source.size() && prog->line_starts.size() < (1u << 24); ++i)
        if (source[i] == u'\n') prog->line_starts.push_back(static_cast<uint32_t>(i + 1));
    try {
        prog->root = parser.program();
    } catch (const ParseError& e) {
        // On a long (minified) line, the column too.
        size_t start = e.pos < source.size() ? e.pos : source.size();
        while (start > 0 && source[start - 1] != u'\n') --start;
        size_t end = start;
        while (end < source.size() && source[end] != u'\n') ++end;
        std::string where = "line " + std::to_string(e.line);
        if (end - start > 500) where += ", column " + std::to_string(e.pos - start + 1);
        error = "SyntaxError: " + e.message + " (" + where + ")";
        return nullptr;
    }
    return prog;
}

}  // namespace fbx::xweb::js
