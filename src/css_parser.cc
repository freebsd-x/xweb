// CSS Syntax 3 (tokenizer, rules, declarations) and Selectors 4 parsing.

#include <unordered_set>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "xweb/css.h"

namespace fbx::xweb::css {

namespace {

constexpr int kMaxBlockDepth = 64;   // nested blocks and :not(:is(...)) past this are dropped

bool isDigit(char c) { return c >= '0' && c <= '9'; }
bool isHex(char c) { return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
bool isNameStart(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (static_cast<unsigned char>(c) >= 0x80);
}
bool isName(char c) { return isNameStart(c) || isDigit(c) || c == '-'; }
bool isWs(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c; });
    return out;
}

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

class Tokenizer {
public:
    explicit Tokenizer(std::string_view in) : in_(in) {}

    std::vector<Token> run() {
        std::vector<Token> out;
        while (true) {
            const size_t begin = pos_;
            Token t = next();
            if (t.type == TokenType::Eof) break;
            t.begin = static_cast<uint32_t>(begin);
            t.end = static_cast<uint32_t>(pos_);
            out.push_back(std::move(t));
        }
        return out;
    }

private:
    [[nodiscard]] char at(size_t off = 0) const { return pos_ + off < in_.size() ? in_[pos_ + off] : '\0'; }
    [[nodiscard]] bool done() const { return pos_ >= in_.size(); }

    [[nodiscard]] bool validEscape(size_t off = 0) const {
        return pos_ + off + 1 < in_.size() && at(off) == '\\' && at(off + 1) != '\n';
    }
    [[nodiscard]] bool startsIdent(size_t off = 0) const {
        const char c = at(off);
        if (pos_ + off >= in_.size()) return false;
        if (c == '-') return isNameStart(at(off + 1)) || at(off + 1) == '-' || validEscape(off + 1);
        return isNameStart(c) || validEscape(off);
    }
    [[nodiscard]] bool startsNumber() const {
        const char c = at();
        if (c == '+' || c == '-') return isDigit(at(1)) || (at(1) == '.' && isDigit(at(2)));
        if (c == '.') return isDigit(at(1));
        return isDigit(c);
    }

    void escape(std::string& out) {
        ++pos_;   // the backslash
        if (done()) {
            appendUtf8(out, 0xFFFD);
            return;
        }
        if (isHex(at())) {
            uint32_t cp = 0;
            for (int i = 0; i < 6 && isHex(at()); ++i) {
                const char c = at();
                cp = cp * 16 + static_cast<uint32_t>(isDigit(c) ? c - '0' : (c | 0x20) - 'a' + 10);
                ++pos_;
            }
            if (isWs(at())) ++pos_;
            appendUtf8(out, cp);
            return;
        }
        out += at();
        ++pos_;
    }

    std::string name() {
        std::string out;
        while (!done()) {
            if (isName(at())) {
                out += at();
                ++pos_;
            } else if (validEscape()) {
                escape(out);
            } else {
                break;
            }
        }
        return out;
    }

    void skipComments() {
        while (at() == '/' && at(1) == '*') {
            const size_t end = in_.find("*/", pos_ + 2);
            pos_ = end == std::string_view::npos ? in_.size() : end + 2;
        }
    }

    Token string(char quote) {
        Token t;
        t.type = TokenType::String;
        ++pos_;
        while (!done()) {
            const char c = at();
            if (c == quote) {
                ++pos_;
                return t;
            }
            if (c == '\n') {
                t.type = TokenType::BadString;
                return t;
            }
            if (c == '\\') {
                if (pos_ + 1 >= in_.size()) {
                    ++pos_;
                    continue;
                }
                if (at(1) == '\n') {
                    pos_ += 2;
                    continue;
                }
                escape(t.text);
                continue;
            }
            t.text += c;
            ++pos_;
        }
        return t;
    }

    Token number() {
        Token t;
        t.type = TokenType::Number;
        const size_t start = pos_;
        t.is_integer = true;
        if (at() == '+' || at() == '-') ++pos_;
        while (isDigit(at())) ++pos_;
        if (at() == '.' && isDigit(at(1))) {
            t.is_integer = false;
            ++pos_;
            while (isDigit(at())) ++pos_;
        }
        if ((at() == 'e' || at() == 'E') &&
            (isDigit(at(1)) || ((at(1) == '+' || at(1) == '-') && isDigit(at(2))))) {
            t.is_integer = false;
            pos_ += 2;
            while (isDigit(at())) ++pos_;
        }
        const std::string text(in_.substr(start, pos_ - start));
        t.number = std::strtod(text.c_str(), nullptr);
        if (!std::isfinite(t.number)) t.number = t.number > 0 ? 1e30 : -1e30;
        if (startsIdent()) {
            t.type = TokenType::Dimension;
            t.text = lower(name());
        } else if (at() == '%') {
            ++pos_;
            t.type = TokenType::Percentage;
        }
        return t;
    }

    Token urlRest() {
        Token t;
        t.type = TokenType::Url;
        while (isWs(at())) ++pos_;
        while (!done()) {
            const char c = at();
            if (c == ')') {
                ++pos_;
                return t;
            }
            if (isWs(c)) {
                while (isWs(at())) ++pos_;
                if (at() == ')' || done()) {
                    if (!done()) ++pos_;
                    return t;
                }
                return badUrl();
            }
            if (c == '"' || c == '\'' || c == '(') return badUrl();
            if (c == '\\') {
                if (!validEscape()) return badUrl();
                escape(t.text);
                continue;
            }
            t.text += c;
            ++pos_;
        }
        return t;
    }

    Token badUrl() {
        Token t;
        t.type = TokenType::BadUrl;
        while (!done() && at() != ')') {
            if (validEscape()) {
                std::string ignored;
                escape(ignored);
            } else {
                ++pos_;
            }
        }
        if (!done()) ++pos_;
        return t;
    }

    Token identLike() {
        Token t;
        std::string n = name();
        if (at() == '(') {
            ++pos_;
            if (lower(n) == "url") {
                size_t look = pos_;
                while (look < in_.size() && isWs(in_[look])) ++look;
                if (look >= in_.size() || (in_[look] != '"' && in_[look] != '\'')) return urlRest();
            }
            t.type = TokenType::Function;
            t.text = lower(n);
            return t;
        }
        t.type = TokenType::Ident;
        t.text = std::move(n);
        return t;
    }

    static Token simple(TokenType type) {
        Token t;
        t.type = type;
        return t;
    }

    Token next() {
        skipComments();
        if (done()) return {};
        const char c = at();
        if (isWs(c)) {
            while (isWs(at())) ++pos_;
            return simple(TokenType::Whitespace);
        }
        if (c == '"' || c == '\'') return string(c);
        if (c == '#') {
            if (isName(at(1)) || validEscape(1)) {
                ++pos_;
                Token t;
                t.type = TokenType::Hash;
                t.is_id = startsIdent();
                t.text = name();
                return t;
            }
        } else if (startsNumber()) {
            return number();
        } else if (c == '-' && at(1) == '-' && at(2) == '>') {
            pos_ += 3;
            return simple(TokenType::Cdc);
        } else if (c == '<' && at(1) == '!' && at(2) == '-' && at(3) == '-') {
            pos_ += 4;
            return simple(TokenType::Cdo);
        } else if (c == '@' && startsIdent(1)) {
            ++pos_;
            Token t;
            t.type = TokenType::AtKeyword;
            t.text = lower(name());
            return t;
        } else if (startsIdent()) {
            return identLike();
        }
        TokenType single = TokenType::Delim;
        switch (c) {
            case '(': single = TokenType::LeftParen; break;
            case ')': single = TokenType::RightParen; break;
            case ',': single = TokenType::Comma; break;
            case ':': single = TokenType::Colon; break;
            case ';': single = TokenType::Semicolon; break;
            case '[': single = TokenType::LeftBracket; break;
            case ']': single = TokenType::RightBracket; break;
            case '{': single = TokenType::LeftBrace; break;
            case '}': single = TokenType::RightBrace; break;
            default: break;
        }
        ++pos_;
        Token t;
        t.type = single;
        if (single == TokenType::Delim) t.text = std::string(1, c);
        return t;
    }

    std::string_view in_;
    size_t pos_ = 0;
};

// ── Token stream helpers ──────────────────────────────────────────────────────

class Stream {
public:
    explicit Stream(const std::vector<Token>& tokens, size_t begin = 0, size_t end = std::string::npos)
        : t_(tokens), pos_(begin), end_(std::min(end, tokens.size())) {}

    [[nodiscard]] bool done() const { return pos_ >= end_; }
    [[nodiscard]] const Token& peek() const { return t_[pos_]; }
    [[nodiscard]] TokenType type() const { return done() ? TokenType::Eof : t_[pos_].type; }
    const Token& take() { return t_[pos_++]; }
    void skipWs() {
        while (!done() && t_[pos_].type == TokenType::Whitespace) ++pos_;
    }
    [[nodiscard]] size_t pos() const { return pos_; }
    [[nodiscard]] size_t end() const { return end_; }
    [[nodiscard]] const std::vector<Token>& tokens() const { return t_; }
    void seek(size_t p) { pos_ = p; }

    // Past one component value (a whole block, if that's what starts here).
    void skipComponent() {
        if (done()) return;
        const TokenType open = t_[pos_].type;
        ++pos_;
        if (open != TokenType::LeftBrace && open != TokenType::LeftBracket && open != TokenType::LeftParen &&
            open != TokenType::Function)
            return;
        std::vector<TokenType> closers{closerOf(open)};
        while (!done() && !closers.empty()) {
            const TokenType ty = t_[pos_].type;
            ++pos_;
            if (ty == closers.back()) closers.pop_back();
            else if (ty == TokenType::LeftBrace || ty == TokenType::LeftBracket || ty == TokenType::LeftParen ||
                     ty == TokenType::Function)
                closers.push_back(closerOf(ty));
        }
    }

    [[nodiscard]] static TokenType closerOf(TokenType open) {
        if (open == TokenType::LeftBrace) return TokenType::RightBrace;
        if (open == TokenType::LeftBracket) return TokenType::RightBracket;
        return TokenType::RightParen;
    }

private:
    const std::vector<Token>& t_;
    size_t pos_, end_;
};

// ── Declarations ──────────────────────────────────────────────────────────────

void parseDeclarationsInto(const std::vector<Token>& tokens, size_t begin, size_t end, std::vector<Declaration>& out) {
    Stream s(tokens, begin, end);
    while (!s.done()) {
        s.skipWs();
        if (s.done()) break;
        if (s.type() == TokenType::Semicolon) {
            s.take();
            continue;
        }
        if (s.type() != TokenType::Ident) {   // bad declaration, or a nested rule: skip it
            while (!s.done() && s.type() != TokenType::Semicolon) {
                const bool block = s.type() == TokenType::LeftBrace;
                s.skipComponent();
                if (block) break;
            }
            continue;
        }
        const size_t start = s.pos();
        Declaration d;
        d.name = s.take().text;
        s.skipWs();
        if (s.type() != TokenType::Colon) {
            s.seek(start);
            while (!s.done() && s.type() != TokenType::Semicolon) {
                const bool block = s.type() == TokenType::LeftBrace;
                s.skipComponent();
                if (block) break;
            }
            continue;
        }
        s.take();
        if (!d.name.starts_with("--")) {
            d.name = lower(d.name);
            d.id = propertyId(d.name);
        }
        s.skipWs();
        const size_t value_begin = s.pos();
        bool nested_rule = false;
        while (!s.done() && s.type() != TokenType::Semicolon) {
            if (s.type() == TokenType::LeftBrace && !d.name.starts_with("--")) nested_rule = true;
            s.skipComponent();
            if (nested_rule) break;
        }
        if (nested_rule) continue;
        size_t value_end = s.pos();
        while (value_end > value_begin && tokens[value_end - 1].type == TokenType::Whitespace) --value_end;
        // A trailing "! important"
        if (value_end > value_begin && tokens[value_end - 1].type == TokenType::Ident &&
            lower(tokens[value_end - 1].text) == "important") {
            size_t k = value_end - 1;
            while (k > value_begin && tokens[k - 1].type == TokenType::Whitespace) --k;
            if (k > value_begin && tokens[k - 1].type == TokenType::Delim && tokens[k - 1].text == "!") {
                d.important = true;
                value_end = k - 1;
                while (value_end > value_begin && tokens[value_end - 1].type == TokenType::Whitespace) --value_end;
            }
        }
        d.value.assign(tokens.begin() + static_cast<std::ptrdiff_t>(value_begin),
                       tokens.begin() + static_cast<std::ptrdiff_t>(value_end));
        out.push_back(std::move(d));
    }
}

// ── Selectors ─────────────────────────────────────────────────────────────────

class SelectorParser {
public:
    SelectorParser(const std::vector<Token>& t, size_t begin, size_t end, int depth, bool relative = false)
        : s_(t, begin, end), depth_(depth), relative_(relative) {}

    bool list(std::vector<ComplexSelector>& out) {
        while (true) {
            ComplexSelector c;
            if (!complex(c)) return false;
            out.push_back(std::move(c));
            s_.skipWs();
            if (s_.done()) return true;
            if (s_.type() != TokenType::Comma) return false;
            s_.take();
        }
    }

private:
    bool complex(ComplexSelector& out) {
        s_.skipWs();
        Combinator next = Combinator::Descendant;
        if (relative_) {
            // :has()'s relative selectors: anchored at the element asked about, by a
            // compound only it matches, and joined to it by the leading combinator (if any).
            if (s_.type() == TokenType::Delim && (s_.peek().text == ">" || s_.peek().text == "+" || s_.peek().text == "~")) {
                const char c = s_.take().text[0];
                next = c == '>' ? Combinator::Child : c == '+' ? Combinator::NextSibling : Combinator::SubsequentSibling;
                s_.skipWs();
            }
            CompoundSelector anchor;
            SimpleSelector a;
            a.kind = SimpleKind::PseudoClass;
            a.name = kHasAnchor;
            anchor.simple.push_back(std::move(a));
            out.parts.push_back(std::move(anchor));
        }
        while (true) {
            CompoundSelector part;
            part.combinator = next;
            if (!compound(part)) return false;
            out.parts.push_back(std::move(part));
            const bool had_ws = s_.type() == TokenType::Whitespace;
            s_.skipWs();
            if (s_.done() || s_.type() == TokenType::Comma) break;
            if (s_.type() == TokenType::Delim && (s_.peek().text == ">" || s_.peek().text == "+" || s_.peek().text == "~")) {
                const char c = s_.take().text[0];
                next = c == '>' ? Combinator::Child : c == '+' ? Combinator::NextSibling : Combinator::SubsequentSibling;
                s_.skipWs();
            } else if (had_ws) {
                next = Combinator::Descendant;
            } else {
                return false;
            }
        }
        out.specificity = specificityOf(out);
        return true;
    }

    static Specificity specificityOf(const ComplexSelector& c) {
        Specificity sp;
        for (const auto& part : c.parts) {
            for (const auto& ss : part.simple) {
                switch (ss.kind) {
                    case SimpleKind::Id: ++sp.ids; break;
                    case SimpleKind::Class:
                    case SimpleKind::Attribute: ++sp.classes; break;
                    case SimpleKind::Type:
                    case SimpleKind::PseudoElement: ++sp.types; break;
                    case SimpleKind::PseudoClass: {
                        if (ss.name == "where" || ss.name == kHasAnchor) break;
                        if (ss.name == "not" || ss.name == "is" || ss.name == "has") {
                            // Takes on the most specific of its arguments.
                            Specificity best;
                            for (const auto& a : ss.args)
                                if (a.specificity.key() > best.key()) best = a.specificity;
                            sp.ids += best.ids;
                            sp.classes += best.classes;
                            sp.types += best.types;
                            break;
                        }
                        ++sp.classes;
                        break;
                    }
                    case SimpleKind::Universal: break;
                }
            }
        }
        return sp;
    }

    bool compound(CompoundSelector& out) {
        // An optional type or universal first.
        if (s_.type() == TokenType::Ident || (s_.type() == TokenType::Delim && s_.peek().text == "*")) {
            SimpleSelector ss;
            if (s_.type() == TokenType::Ident) {
                ss.kind = SimpleKind::Type;
                ss.name = lower(s_.take().text);
            } else {
                s_.take();
                ss.kind = SimpleKind::Universal;
            }
            // Namespaces ("svg|rect") aren't supported, and neither is the rule.
            if (s_.type() == TokenType::Delim && s_.peek().text == "|") return false;
            out.simple.push_back(std::move(ss));
        }
        while (!s_.done()) {
            const TokenType ty = s_.type();
            if (ty == TokenType::Hash) {
                if (!s_.peek().is_id) return false;
                SimpleSelector ss;
                ss.kind = SimpleKind::Id;
                ss.name = s_.take().text;
                out.simple.push_back(std::move(ss));
            } else if (ty == TokenType::Delim && s_.peek().text == ".") {
                s_.take();
                if (s_.type() != TokenType::Ident) return false;
                SimpleSelector ss;
                ss.kind = SimpleKind::Class;
                ss.name = s_.take().text;
                out.simple.push_back(std::move(ss));
            } else if (ty == TokenType::LeftBracket) {
                if (!attribute(out)) return false;
            } else if (ty == TokenType::Colon) {
                if (!pseudo(out)) return false;
            } else {
                break;
            }
        }
        return !out.simple.empty();
    }

    bool attribute(CompoundSelector& out) {
        s_.take();
        s_.skipWs();
        if (s_.type() != TokenType::Ident) return false;
        SimpleSelector ss;
        ss.kind = SimpleKind::Attribute;
        ss.name = lower(s_.take().text);
        s_.skipWs();
        if (s_.type() == TokenType::RightBracket) {
            s_.take();
            out.simple.push_back(std::move(ss));
            return true;
        }
        if (s_.type() != TokenType::Delim) return false;
        const std::string op = s_.take().text;
        if (op == "=") {
            ss.op = AttrOp::Equals;
        } else {
            if (s_.type() != TokenType::Delim || s_.peek().text != "=") return false;
            s_.take();
            if (op == "~") ss.op = AttrOp::Includes;
            else if (op == "|") ss.op = AttrOp::DashMatch;
            else if (op == "^") ss.op = AttrOp::Prefix;
            else if (op == "$") ss.op = AttrOp::Suffix;
            else if (op == "*") ss.op = AttrOp::Substring;
            else return false;
        }
        s_.skipWs();
        if (s_.type() != TokenType::Ident && s_.type() != TokenType::String) return false;
        ss.value = s_.take().text;
        s_.skipWs();
        if (s_.type() == TokenType::Ident) {
            const std::string flag = lower(s_.take().text);
            if (flag == "i") ss.case_insensitive = true;
            else if (flag != "s") return false;
            s_.skipWs();
        }
        if (s_.type() != TokenType::RightBracket) return false;
        s_.take();
        out.simple.push_back(std::move(ss));
        return true;
    }

    // "an+b" from a :nth-child(...) argument, as text: its tokens split it oddly.
    static bool parseNth(std::string text, int& a, int& b) {
        text.erase(std::remove_if(text.begin(), text.end(), isWs), text.end());
        text = lower(text);
        if (text == "odd") { a = 2; b = 1; return true; }
        if (text == "even") { a = 2; b = 0; return true; }
        const size_t n = text.find('n');
        const auto toInt = [](std::string_view v, int& into) {
            if (v.starts_with('+')) v.remove_prefix(1);
            const auto r = std::from_chars(v.data(), v.data() + v.size(), into);
            return r.ec == std::errc{} && r.ptr == v.data() + v.size();
        };
        if (n == std::string::npos) {
            a = 0;
            return toInt(text, b);
        }
        const std::string_view coeff = std::string_view(text).substr(0, n);
        if (coeff.empty() || coeff == "+") a = 1;
        else if (coeff == "-") a = -1;
        else if (!toInt(coeff, a)) return false;
        const std::string_view rest = std::string_view(text).substr(n + 1);
        if (rest.empty()) {
            b = 0;
            return true;
        }
        return toInt(rest, b);
    }

    bool pseudo(CompoundSelector& out) {
        s_.take();
        bool element = false;
        if (s_.type() == TokenType::Colon) {
            s_.take();
            element = true;
        }
        SimpleSelector ss;
        ss.kind = element ? SimpleKind::PseudoElement : SimpleKind::PseudoClass;
        if (s_.type() == TokenType::Ident) {
            ss.name = lower(s_.take().text);
            static constexpr std::string_view legacy[] = {"before", "after", "first-line", "first-letter"};
            if (!element && std::find(std::begin(legacy), std::end(legacy), ss.name) != std::end(legacy))
                ss.kind = SimpleKind::PseudoElement;
            out.simple.push_back(std::move(ss));
            return true;
        }
        if (s_.type() != TokenType::Function) return false;
        ss.name = s_.peek().text;
        const size_t fn = s_.pos();
        s_.skipComponent();
        const size_t arg_begin = fn + 1;
        const size_t arg_end = s_.pos() - 1;
        const auto& tokens = s_.tokens();
        if (depth_ >= kMaxBlockDepth) return false;
        if (ss.name == "not" || ss.name == "is" || ss.name == "where" || ss.name == "matches" ||
            ss.name == "-webkit-any" || ss.name == "-moz-any") {
            if (ss.name != "not" && ss.name != "where") ss.name = "is";
            SelectorParser inner(tokens, arg_begin, arg_end, depth_ + 1);
            if (!inner.list(ss.args)) {
                if (ss.name == "not") return false;
                ss.args.clear();   // :is() and :where() forgive: this matches nothing
            }
        } else if (ss.name == "has") {
            if (relative_) return false;   // not inside another :has()
            SelectorParser inner(tokens, arg_begin, arg_end, depth_ + 1, true);
            if (!inner.list(ss.args)) return false;
        } else if (ss.name == "host" || ss.name == "host-context" || ss.name == "slotted") {
            // Shadow DOM's: :host(sel), :host-context(sel), ::slotted(sel).
            SelectorParser inner(tokens, arg_begin, arg_end, depth_ + 1);
            if (!inner.list(ss.args)) return false;
        } else if (ss.name.starts_with("nth-")) {
            std::string text;
            for (size_t i = arg_begin; i < arg_end && i < tokens.size(); ++i) {
                const Token& t = tokens[i];
                if (t.type == TokenType::Ident) {
                    if (lower(t.text) == "of") {
                        // :nth-child(An+B of S), :nth-last-child(...): counting those matching S.
                        if (ss.name != "nth-child" && ss.name != "nth-last-child") return false;
                        SelectorParser inner(tokens, i + 1, arg_end, depth_ + 1);
                        if (!inner.list(ss.args) || ss.args.empty()) return false;
                        break;
                    }
                    text += t.text;
                } else if (t.type == TokenType::Number) {
                    if (t.number >= 0 && !text.empty() && text.back() != '+' && text.back() != '-') text += "+";
                    text += std::to_string(static_cast<int>(t.number));
                } else if (t.type == TokenType::Dimension) {
                    text += std::to_string(static_cast<int>(t.number)) + t.text;
                } else if (t.type == TokenType::Delim) {
                    text += t.text;
                }
            }
            if (!parseNth(text, ss.a, ss.b)) return false;
        } else if (ss.name == "part" && ss.kind == SimpleKind::PseudoElement) {
            // ::part(name ...): the names, space separated.
            for (size_t i = arg_begin; i < arg_end && i < tokens.size(); ++i) {
                if (tokens[i].type == TokenType::Whitespace) continue;
                if (tokens[i].type != TokenType::Ident) return false;
                if (!ss.value.empty()) ss.value += ' ';
                ss.value += tokens[i].text;
            }
            if (ss.value.empty()) return false;
        } else if (ss.name == "lang" || ss.name == "dir") {
            // (Several, a comma between: any of them.)
            for (size_t i = arg_begin; i < arg_end && i < tokens.size(); ++i)
                if (tokens[i].type == TokenType::Ident || tokens[i].type == TokenType::String) ss.value += (ss.value.empty() ? "" : ",") + tokens[i].text;
        } else {
            return false;   // :has() and anything else we can't evaluate: drop the rule
        }
        out.simple.push_back(std::move(ss));
        return true;
    }

    Stream s_;
    int depth_;
    bool relative_ = false;
};

// ── Rules ─────────────────────────────────────────────────────────────────────

// What @supports asks, answered for this engine: a property it knows, with a value it can
// work out. What it doesn't know is refused: a page asks to have something else in its
// place (a part faded in by animation-timeline stayed unseen when that was said to be known).
bool propertyKnown(std::string_view name) {
    static const std::unordered_set<std::string_view> kKnown = {
        "accent-color", "align-content", "align-items", "align-self", "all", "animation", "animation-delay",
        "animation-direction", "animation-duration", "animation-fill-mode", "animation-iteration-count",
        "animation-name", "animation-play-state", "animation-timing-function", "appearance", "aspect-ratio",
        "backdrop-filter", "backface-visibility", "background", "background-attachment", "background-blend-mode",
        "background-clip", "background-color", "background-image", "background-origin", "background-position",
        "background-position-x", "background-position-y",
        "background-repeat", "background-size", "block-size", "border", "border-block", "border-bottom",
        "border-bottom-color", "border-bottom-left-radius", "border-bottom-right-radius", "border-bottom-style",
        "border-bottom-width", "border-collapse", "border-color", "border-image", "border-inline", "border-left",
        "border-left-color", "border-left-style", "border-left-width", "border-radius", "border-right",
        "border-right-color", "border-right-style", "border-right-width", "border-spacing", "border-style",
        "border-top", "border-top-color", "border-top-left-radius", "border-top-right-radius", "border-top-style",
        "border-top-width", "border-width", "bottom", "box-orient", "box-shadow", "box-sizing", "break-after",
        "break-before", "break-inside", "caption-side", "caret-color", "clear", "clip", "clip-path", "color",
        "color-scheme", "column-count", "column-fill", "column-gap", "column-rule", "column-span", "column-width",
        "columns", "contain", "container", "container-name", "container-type", "content", "counter-increment",
        "counter-reset", "counter-set", "cursor", "direction", "display", "empty-cells", "fill", "fill-opacity",
        "fill-rule", "filter", "flex", "flex-basis", "flex-direction", "flex-flow", "flex-grow", "flex-shrink",
        "flex-wrap", "float", "font", "font-display", "font-family", "font-feature-settings", "font-kerning",
        "font-optical-sizing", "font-size", "font-stretch", "font-style", "font-synthesis", "font-variant",
        "font-variant-numeric", "font-variation-settings", "font-weight", "gap", "grid", "grid-area",
        "grid-auto-columns", "grid-auto-flow", "grid-auto-rows", "grid-column", "grid-column-end", "grid-column-gap",
        "grid-column-start", "grid-gap", "grid-row", "grid-row-end", "grid-row-gap", "grid-row-start",
        "grid-template", "grid-template-areas", "grid-template-columns", "grid-template-rows", "height", "hyphens",
        "image-rendering", "inline-size", "inset", "inset-block", "inset-inline", "isolation", "justify-content",
        "justify-items", "justify-self", "left", "letter-spacing", "line-break", "line-clamp", "line-height",
        "list-style", "list-style-image", "list-style-position", "list-style-type", "margin", "margin-block",
        "margin-bottom", "margin-inline", "margin-left", "margin-right", "margin-top", "mask", "mask-border",
        "mask-image", "mask-position", "mask-repeat", "mask-size", "max-block-size", "max-height", "max-inline-size",
        "max-width", "min-block-size", "min-height", "min-inline-size", "min-width", "mix-blend-mode", "object-fit",
        "object-position", "opacity", "order", "orphans", "outline", "outline-color", "outline-offset",
        "outline-style", "outline-width", "overflow", "overflow-anchor", "overflow-wrap", "overflow-x", "overflow-y",
        "overscroll-behavior", "padding", "padding-block", "padding-bottom", "padding-inline", "padding-left",
        "padding-right", "padding-top", "page-break-after", "page-break-before", "page-break-inside", "paint-order",
        "perspective", "place-content", "place-items", "place-self", "pointer-events", "position",
        "print-color-adjust", "quotes", "resize", "right", "rotate", "row-gap", "scale", "scroll-behavior",
        "scroll-margin-top", "scroll-padding-top", "scroll-snap-align", "scroll-snap-stop", "scroll-snap-type",
        "scrollbar-gutter", "scrollbar-width", "shape-rendering", "stop-color", "stop-opacity", "stroke",
        "stroke-dasharray", "stroke-dashoffset", "stroke-linecap", "stroke-linejoin", "stroke-miterlimit",
        "stroke-opacity", "stroke-width", "tab-size", "table-layout", "text-align", "text-align-last",
        "text-decoration", "text-decoration-color", "text-decoration-line", "text-decoration-skip-ink",
        "text-decoration-style", "text-decoration-thickness", "text-indent", "text-overflow", "text-rendering",
        "text-shadow", "text-transform", "text-underline-offset", "text-underline-position", "text-wrap",
        "text-wrap-mode", "text-wrap-style", "top", "touch-action", "transform", "transform-origin", "transition", "transition-delay",
        "transition-duration", "transition-property", "transition-timing-function", "translate", "unicode-bidi",
        "user-select", "vector-effect", "vertical-align", "visibility", "white-space", "white-space-collapse", "widows", "width",
        "will-change", "word-break", "word-spacing", "word-wrap", "writing-mode", "z-index", "zoom",
    };
    if (name.starts_with("--") || kKnown.contains(name)) return true;
    for (const std::string_view family : {"border-", "margin-", "padding-", "inset-", "background-", "mask-", "scroll-margin-", "scroll-padding-", "overscroll-behavior-"})
        if (name.starts_with(family)) return name != "border-shape";
    // Of the old names with -webkit-, those every browser has. (-webkit-touch-callout and
    // -webkit-hyphens are how pages tell Safari.)
    for (const std::string_view old : {"-webkit-appearance", "-webkit-background-clip", "-webkit-box-orient", "-webkit-box-shadow", "-webkit-line-clamp", "-webkit-text-fill-color",
                                       "-webkit-mask", "-webkit-user-select", "-webkit-transform", "-webkit-transition", "-webkit-animation", "-webkit-filter", "-webkit-clip-path"})
        if (name == old || (old == "-webkit-mask" && name.starts_with("-webkit-mask-"))) return true;
    return false;
}

bool declarationSupported(const std::string& name, const std::vector<Token>& value) {
    if (!propertyKnown(name)) return false;
    if (name.starts_with("--")) return true;
    bool any = false;
    std::vector<std::string> inside;   // the functions we're in
    for (const Token& t : value) {
        if (t.type == TokenType::Whitespace) continue;
        any = true;
        const std::string text = lower(t.text);
        if (t.type == TokenType::LeftParen) inside.emplace_back();
        else if (t.type == TokenType::RightParen && !inside.empty()) inside.pop_back();
        else if (t.type == TokenType::Function) {
            for (const char* f : {"anchor", "anchor-size", "image-set", "cross-fade", "element", "paint", "if", "random", "sibling-index", "sibling-count", "contrast-color", "shape", "calc-size"})
                if (text == f) return false;
            inside.push_back(text);
        } else if (t.type == TokenType::Ident) {
            if (text == "masonry" || text == "grid-lanes" || (text == "subgrid" && !name.starts_with("grid"))) return false;
            // (A colour made from another: of red, green and blue only.)
            if (text == "from" && !inside.empty() && inside.back() != "rgb" && inside.back() != "rgba" && !inside.back().ends_with("conic-gradient")) return false;
        }
    }
    return any;
}

bool supportsTokens(const std::vector<Token>& q, size_t begin, size_t end, int depth) {
    if (depth > 32) return false;
    size_t i = begin;
    const auto skip_ws = [&] {
        while (i < end && q[i].type == TokenType::Whitespace) ++i;
    };
    bool result = true, have = false, use_or = false, negate = false;
    while (true) {
        skip_ws();
        if (i >= end) break;
        const Token& t = q[i];
        if (t.type == TokenType::Ident) {
            const std::string word = lower(t.text);
            if (word == "not") negate = true;
            else if (word == "or") use_or = true;
            else if (word == "and") use_or = false;
            else return false;
            ++i;
            continue;
        }
        if (t.type != TokenType::LeftParen && t.type != TokenType::Function) return false;
        // To the matching close.
        size_t close = i + 1;
        for (int nesting = 1; close < end; ++close) {
            const TokenType ty = q[close].type;
            if (ty == TokenType::LeftParen || ty == TokenType::Function) ++nesting;
            else if (ty == TokenType::RightParen && --nesting == 0) break;
        }
        bool part = false;
        if (t.type == TokenType::Function) {
            part = lower(t.text) == "selector";
        } else {
            size_t colon = i + 1;
            int nesting = 0;
            for (; colon < close; ++colon) {
                const TokenType ty = q[colon].type;
                if (ty == TokenType::LeftParen || ty == TokenType::Function) ++nesting;
                else if (ty == TokenType::RightParen) --nesting;
                else if (ty == TokenType::Colon && nesting == 0) break;
            }
            if (colon < close) {
                std::string name;
                for (size_t k = i + 1; k < colon; ++k)
                    if (q[k].type == TokenType::Ident) name = lower(q[k].text);
                part = declarationSupported(name, std::vector<Token>(q.begin() + static_cast<std::ptrdiff_t>(colon) + 1, q.begin() + static_cast<std::ptrdiff_t>(close)));
            } else {
                part = supportsTokens(q, i + 1, close, depth + 1);
            }
        }
        if (negate) part = !part;
        negate = false;
        result = !have ? part : use_or ? (result || part) : (result && part);
        have = true;
        i = std::min(close + 1, end);
    }
    return have && result;
}

bool supportsMatches(const std::vector<Token>& query) { return supportsTokens(query, 0, query.size(), 0); }

class SheetParser {
public:
    SheetParser(const std::vector<Token>& tokens, std::string_view source) : tokens_(tokens), source_(source) {}

    void parseRange(size_t begin, size_t end, std::vector<std::vector<Token>>& media, Stylesheet& out, int depth) {
        Stream s(tokens_, begin, end);
        while (!s.done()) {
            const TokenType ty = s.type();
            if (ty == TokenType::Whitespace || ty == TokenType::Cdo || ty == TokenType::Cdc) {
                s.take();
            } else if (ty == TokenType::AtKeyword) {
                atRule(s, media, out, depth);
            } else {
                qualifiedRule(s, media, out);
            }
        }
    }

private:
    // Finds this at-rule's prelude end and block, if any.
    static bool findBlock(Stream& s, size_t& block_begin, size_t& block_end) {
        while (!s.done()) {
            if (s.type() == TokenType::Semicolon) {
                s.take();
                return false;
            }
            if (s.type() == TokenType::LeftBrace) {
                block_begin = s.pos() + 1;
                s.skipComponent();
                block_end = s.pos() > block_begin ? s.pos() - 1 : block_begin;
                return true;
            }
            s.skipComponent();
        }
        return false;
    }

    void atRule(Stream& s, std::vector<std::vector<Token>>& media, Stylesheet& out, int depth) {
        const std::string name = lower(s.take().text);
        const size_t prelude = s.pos();
        size_t begin = 0, end = 0;
        const bool has_block = findBlock(s, begin, end);
        const size_t prelude_end = has_block ? begin - 1 : s.pos();
        const auto preludeTokens = [&] {
            size_t e = prelude_end;
            if (!has_block && e > prelude && tokens_[e - 1].type == TokenType::Semicolon) --e;
            return std::vector<Token>(tokens_.begin() + static_cast<std::ptrdiff_t>(prelude),
                                      tokens_.begin() + static_cast<std::ptrdiff_t>(e));
        };
        if (name == "layer" && !has_block) {   // `@layer a, b;`: their order
            for (const std::string& n : layerNames(preludeTokens(), out)) layerIndex(out, n);
            return;
        }
        if (name == "import" && !has_block) {
            // url, then perhaps layer(...), supports(...), then a media query list.
            const std::vector<Token> prelude = preludeTokens();
            size_t i = 0;
            while (i < prelude.size() && prelude[i].type == TokenType::Whitespace) ++i;
            std::string url;
            if (i < prelude.size() && (prelude[i].type == TokenType::String || prelude[i].type == TokenType::Url)) {
                url = prelude[i++].text;
            } else if (i < prelude.size() && prelude[i].type == TokenType::Function && lower(prelude[i].text) == "url") {
                // url("...") with a quoted string comes as a function.
                for (++i; i < prelude.size() && prelude[i].type != TokenType::RightParen; ++i)
                    if (prelude[i].type == TokenType::String) url = prelude[i].text;
                if (i < prelude.size()) ++i;
            }
            if (url.empty()) return;
            const auto skipArgs = [&](size_t& k) {   // past a function's matching )
                int depth = 0;
                for (; k < prelude.size(); ++k) {
                    if (prelude[k].type == TokenType::Function || prelude[k].type == TokenType::LeftParen) ++depth;
                    else if (prelude[k].type == TokenType::RightParen && --depth == 0) { ++k; return; }
                }
            };
            std::vector<Token> media;
            while (i < prelude.size()) {
                const Token& t = prelude[i];
                if (t.type == TokenType::Function && lower(t.text) == "layer") { skipArgs(i); continue; }
                if (t.type == TokenType::Ident && lower(t.text) == "layer" && media.empty()) { ++i; continue; }
                if (t.type == TokenType::Function && lower(t.text) == "supports") {
                    const size_t from = i + 1;
                    skipArgs(i);
                    const std::vector<Token> cond(prelude.begin() + static_cast<std::ptrdiff_t>(from), prelude.begin() + static_cast<std::ptrdiff_t>(i - 1));
                    if (!supportsMatches(cond)) return;   // not for this browser
                    continue;
                }
                media.push_back(t);
                ++i;
            }
            while (!media.empty() && media.back().type == TokenType::Whitespace) media.pop_back();
            while (!media.empty() && media.front().type == TokenType::Whitespace) media.erase(media.begin());
            out.imports.push_back(url);
            out.import_media.push_back(std::move(media));
            return;
        }
        if (!has_block || depth >= kMaxBlockDepth) return;
        if (name == "media") {
            media.push_back(preludeTokens());
            parseRange(begin, end, media, out, depth + 1);
            media.pop_back();
        } else if (name == "supports") {
            if (supportsMatches(preludeTokens())) parseRange(begin, end, media, out, depth + 1);
        } else if (name == "layer") {
            // Its rules, in it (the cascade puts what's in no layer over them).
            const std::vector<std::string> names = layerNames(preludeTokens(), out);
            const uint16_t before = layer_;
            layer_ = layerIndex(out, names.empty() ? std::string("\x01") + std::to_string(++anonymous_layers_) : names.front());
            parseRange(begin, end, media, out, depth + 1);
            layer_ = before;
        } else if (name == "container") {
            if (pushContainer(preludeTokens())) {
                parseRange(begin, end, media, out, depth + 1);
                containers_.pop_back();
            }
        }
        else if (name == "scope") {
            if (auto scope = scopeOf(prelude, prelude_end)) {
                scopes_.push_back(std::move(*scope));
                parseRange(begin, end, media, out, depth + 1);
                scopes_.pop_back();
            }
        }
        else if (name == "font-face") {
            FontFaceRule face;
            parseDeclarationsInto(tokens_, begin, end, face.declarations);
            for (const Declaration& d : face.declarations) {
                if (d.name != "unicode-range" || d.value.empty()) continue;
                const size_t from = d.value.front().begin, to = d.value.back().end;
                if (from <= to && to <= source_.size()) face.unicode_range = std::string(source_.substr(from, to - from));
            }
            face.media = media;
            out.font_faces.push_back(std::move(face));
        }
        else if (name == "property") {
            PropertyRule p;
            for (const Token& t : preludeTokens())
                if (t.type == TokenType::Ident && t.text.starts_with("--")) p.name = t.text;
            std::vector<Declaration> decls;
            parseDeclarationsInto(tokens_, begin, end, decls);
            bool any = false, inherits_said = false;
            for (const Declaration& d : decls) {
                if (d.name == "inherits") {
                    inherits_said = true;
                    p.inherits = !(d.value.size() == 1 && lower(d.value[0].text) == "false");
                } else if (d.name == "initial-value") {
                    p.initial = d.value;
                } else if (d.name == "syntax" && !d.value.empty() && d.value[0].text == "*") {
                    any = true;
                }
            }
            // (An initial value is needed but for "*".)
            if (!p.name.empty() && inherits_said && (p.initial || any)) out.properties.push_back(std::move(p));
        }
        else if (name == "keyframes" || name == "-webkit-keyframes") {
            KeyframesRule k;
            for (const Token& t : preludeTokens())
                if (t.type == TokenType::Ident || t.type == TokenType::String) k.name = t.text;
            Stream f(tokens_, begin, end);
            while (!f.done() && k.frames.size() < 1000) {
                KeyframesRule::Frame frame;
                while (!f.done() && f.type() != TokenType::LeftBrace) {
                    const Token& t = tokens_[f.pos()];
                    if (t.type == TokenType::Percentage && t.number >= 0 && t.number <= 100) frame.offsets.push_back(static_cast<float>(t.number / 100));
                    else if (t.type == TokenType::Ident && lower(t.text) == "from") frame.offsets.push_back(0);
                    else if (t.type == TokenType::Ident && lower(t.text) == "to") frame.offsets.push_back(1);
                    f.skipComponent();
                }
                if (f.done()) break;
                const size_t from = f.pos() + 1;
                f.skipComponent();
                parseDeclarationsInto(tokens_, from, f.pos() > from ? f.pos() - 1 : from, frame.declarations);
                if (!frame.offsets.empty()) k.frames.push_back(std::move(frame));
            }
            k.media = media;
            if (!k.name.empty()) out.keyframes.push_back(std::move(k));
        }
        // @page, @counter-style...: nothing uses them yet.
    }

    void qualifiedRule(Stream& s, std::vector<std::vector<Token>>& media, Stylesheet& out) {
        const size_t begin = s.pos();
        while (!s.done() && s.type() != TokenType::LeftBrace) s.skipComponent();
        if (s.done()) return;   // no block: not a rule
        const size_t prelude_end = s.pos();
        const size_t block = s.pos() + 1;
        s.skipComponent();
        const size_t block_end = s.pos() > block ? s.pos() - 1 : block;
        if (!scopes_.empty()) {
            if (const std::string sel = scopedSelectors(sourceOf(begin, prelude_end), scopes_.back()); !sel.empty())
                styleRule(sel, block, block_end, media, out, 1);
            return;
        }
        Rule rule;
        SelectorParser selectors(tokens_, begin, prelude_end, 0);
        if (!selectors.list(rule.selectors)) return;
        parseDeclarationsInto(tokens_, block, block_end, rule.declarations);
        if (!rule.declarations.empty()) {
            rule.media = media;
            rule.containers = containers_;
            rule.layer = layer_;
            out.rules.push_back(std::move(rule));
        }
        nestedRules(sourceOf(begin, prelude_end), block, block_end, media, out, 1);
    }

    // ── @scope (roots) to (limits) ──
    // Its rules, flattened: what each selects must be a root or in one, and not a limit
    // or in one. Neither counts for how specific it is.

    struct Scope { std::string roots, limits; };   // selectors, as :where() takes them; limits may be empty

    static std::string scopedSelectors(const std::string& inner, const Scope& scope) {
        const std::string root = ":where(" + scope.roots + ")";
        std::string within = ":where(" + root + ", " + root + " *)";
        if (!scope.limits.empty()) within += ":not(:where(" + scope.limits + ", :is(" + scope.limits + ") *))";
        return eachScoped(inner, root, false, within);
    }

    // Each selector of a list with :scope and & made `root`; one that starts with a combinator
    // (or any that names no root, if `relative`) after it; `within` put on what's selected.
    static std::string eachScoped(const std::string& list, const std::string& root, bool relative, const std::string& within) {
        const std::vector<Token> t = tokenize(list);
        std::string out, part;
        bool named = false, combinator = false;
        size_t element = std::string::npos;   // where its ::before or the like begins
        int depth = 0;
        const auto finish = [&] {
            const size_t end = part.find_last_not_of(" \t\n\r\f");
            if (end != std::string::npos) {
                part.resize(end + 1);
                part.insert(std::min(element, part.size()), within);
                if (!out.empty()) out += ", ";
                out += (combinator || (relative && !named) ? root + " " : std::string{}) + part;
            }
            part.clear();
            named = combinator = false;
            element = std::string::npos;
        };
        for (size_t i = 0; i < t.size() && t[i].type != TokenType::Eof; ++i) {
            const Token& tok = t[i];
            if (tok.type == TokenType::Function || tok.type == TokenType::LeftParen || tok.type == TokenType::LeftBracket) ++depth;
            else if ((tok.type == TokenType::RightParen || tok.type == TokenType::RightBracket) && depth > 0) --depth;
            if (tok.type == TokenType::Comma && depth == 0) {
                finish();
                continue;
            }
            if (part.empty() && tok.type == TokenType::Whitespace) continue;
            if (tok.type == TokenType::Delim && tok.text == "&") {
                part += root;
                named = true;
                continue;
            }
            if (tok.type == TokenType::Delim && part.empty() && (tok.text == ">" || tok.text == "+" || tok.text == "~")) combinator = true;
            if (tok.type == TokenType::Colon && i + 1 < t.size()) {
                const std::string name = t[i + 1].type == TokenType::Ident ? lower(t[i + 1].text) : std::string{};
                const bool second = i > 0 && t[i - 1].type == TokenType::Colon;
                if (name == "scope" && !second) {
                    part += root + ":not([-x-none])";   // (as specific as a pseudo-class)
                    named = true;
                    ++i;
                    continue;
                }
                if (depth == 0 && element == std::string::npos &&
                    (t[i + 1].type == TokenType::Colon || name == "before" || name == "after" || name == "first-line" || name == "first-letter"))
                    element = part.size();
            }
            part += tok.end <= list.size() && tok.begin <= tok.end ? list.substr(tok.begin, tok.end - tok.begin) : tok.text;
        }
        finish();
        return out;
    }

    // The scope a prelude names. None without roots (it'd be the <style>'s parent) or if it can't be read.
    [[nodiscard]] std::optional<Scope> scopeOf(size_t begin, size_t end) const {
        std::string parts[2];
        Stream s(tokens_, begin, end);
        for (int i = 0; i < 2; ++i) {
            s.skipWs();
            if (i == 1) {
                if (s.done()) break;
                if (s.type() != TokenType::Ident || lower(s.take().text) != "to") return std::nullopt;
                s.skipWs();
            }
            if (s.done() || s.type() != TokenType::LeftParen) return std::nullopt;
            const size_t from = s.pos() + 1;
            s.skipComponent();
            parts[i] = sourceOf(from, s.pos() > from ? s.pos() - 1 : from);
            if (parts[i].empty()) return std::nullopt;
        }
        s.skipWs();
        if (!s.done()) return std::nullopt;
        Scope scope{scopes_.empty() ? parts[0] : scopedSelectors(parts[0], scopes_.back()), {}};
        if (!parts[1].empty()) scope.limits = eachScoped(parts[1], ":where(" + scope.roots + ")", true, {});
        return scope;
    }

    // ── Nesting (CSS Nesting) ──
    // A style rule's block can hold rules of its own, flattened here: a nested selector's &
    // is its parent (as :is(parent)), and one without & is inside it. Nested @media and
    // @supports hold the parent's declarations under their condition. (Next.js's CSS
    // modules nest: velog.io's header was all nested rules.)

    [[nodiscard]] std::string sourceOf(size_t begin, size_t end) const {
        while (begin < end && tokens_[begin].type == TokenType::Whitespace) ++begin;
        while (end > begin && tokens_[end - 1].type == TokenType::Whitespace) --end;
        if (begin >= end) return {};
        const uint32_t from = tokens_[begin].begin, to = tokens_[end - 1].end;
        return from <= to && to <= source_.size() ? std::string(source_.substr(from, to - from)) : std::string{};
    }

    // The nested selector list `inner` made absolute under `parent`.
    static std::string combineSelectors(const std::string& parent, const std::string& inner) {
        const std::vector<Token> t = tokenize(inner);
        const std::string wrapped = ":is(" + parent + ")";
        std::string out, part;
        bool has_amp = false;
        int depth = 0;
        const auto finish = [&] {
            size_t a = part.find_first_not_of(" \t\n\r\f"), b = part.find_last_not_of(" \t\n\r\f");
            const std::string trimmed = a == std::string::npos ? std::string{} : part.substr(a, b - a + 1);
            if (!trimmed.empty()) {
                if (!out.empty()) out += ", ";
                out += has_amp ? trimmed : wrapped + " " + trimmed;
            }
            part.clear();
            has_amp = false;
        };
        for (const Token& tok : t) {
            if (tok.type == TokenType::Eof) break;
            const std::string text = tok.end <= inner.size() && tok.begin <= tok.end ? inner.substr(tok.begin, tok.end - tok.begin) : tok.text;
            if (tok.type == TokenType::Function || tok.type == TokenType::LeftParen || tok.type == TokenType::LeftBracket) ++depth;
            else if ((tok.type == TokenType::RightParen || tok.type == TokenType::RightBracket) && depth > 0) --depth;
            if (tok.type == TokenType::Comma && depth == 0) {
                finish();
                continue;
            }
            if (tok.type == TokenType::Delim && tok.text == "&") {
                part += wrapped;
                has_amp = true;
                continue;
            }
            part += text;
        }
        finish();
        return out;
    }

    void nestedRules(const std::string& parent, size_t begin, size_t end, std::vector<std::vector<Token>>& media, Stylesheet& out, int depth) {
        if (depth > 16 || parent.empty() || out.rules.size() > 200000) return;
        Stream s(tokens_, begin, end);
        while (!s.done()) {
            s.skipWs();
            if (s.done()) break;
            if (s.type() == TokenType::Semicolon) {
                s.take();
                continue;
            }
            const size_t start = s.pos();
            if (s.type() == TokenType::AtKeyword) {
                const std::string name = lower(s.take().text);
                const size_t prelude = s.pos();
                while (!s.done() && s.type() != TokenType::LeftBrace && s.type() != TokenType::Semicolon) s.skipComponent();
                if (s.done() || s.type() == TokenType::Semicolon) {
                    if (!s.done()) s.take();
                    continue;
                }
                const size_t prelude_end = s.pos(), inner = s.pos() + 1;
                s.skipComponent();
                const size_t inner_end = s.pos() > inner ? s.pos() - 1 : inner;
                std::vector<Token> condition;
                for (size_t i = prelude; i < prelude_end; ++i)
                    if (!(condition.empty() && tokens_[i].type == TokenType::Whitespace)) condition.push_back(tokens_[i]);
                while (!condition.empty() && condition.back().type == TokenType::Whitespace) condition.pop_back();
                if (name == "media") {
                    media.push_back(condition);
                    nestedBlock(parent, inner, inner_end, media, out, depth + 1);
                    media.pop_back();
                } else if (name == "supports") {
                    if (supportsMatches(condition)) nestedBlock(parent, inner, inner_end, media, out, depth + 1);
                } else if (name == "container") {
                    if (pushContainer(condition)) {
                        nestedBlock(parent, inner, inner_end, media, out, depth + 1);
                        containers_.pop_back();
                    }
                } else if (name == "layer") {
                    const std::vector<std::string> names = layerNames(condition, out);
                    const uint16_t before = layer_;
                    layer_ = layerIndex(out, names.empty() ? std::string("\x01") + std::to_string(++anonymous_layers_) : names.front());
                    nestedBlock(parent, inner, inner_end, media, out, depth + 1);
                    layer_ = before;
                } else if (name == "scope") {
                    nestedBlock(parent, inner, inner_end, media, out, depth + 1);
                }
                continue;
            }
            // A declaration ends at ';'; a rule has a block first.
            const bool custom = s.type() == TokenType::Ident && s.peek().text.starts_with("--");
            while (!s.done() && s.type() != TokenType::Semicolon && s.type() != TokenType::LeftBrace) s.skipComponent();
            if (s.done() || s.type() == TokenType::Semicolon) {
                if (!s.done()) s.take();
                continue;
            }
            const size_t prelude_end = s.pos(), inner = s.pos() + 1;
            s.skipComponent();
            const size_t inner_end = s.pos() > inner ? s.pos() - 1 : inner;
            if (custom) continue;
            const std::string selector = combineSelectors(parent, sourceOf(start, prelude_end));
            if (selector.empty()) continue;
            styleRule(selector, inner, inner_end, media, out, depth + 1);
        }
    }

    // The parent's own declarations in a nested @media/@supports block, and its rules.
    void nestedBlock(const std::string& parent, size_t begin, size_t end, std::vector<std::vector<Token>>& media, Stylesheet& out, int depth) {
        styleRule(parent, begin, end, media, out, depth);
    }

    void styleRule(const std::string& selector, size_t begin, size_t end, std::vector<std::vector<Token>>& media, Stylesheet& out, int depth) {
        std::vector<Token> t = tokenize(selector);
        while (!t.empty() && (t.back().type == TokenType::Eof || t.back().type == TokenType::Whitespace)) t.pop_back();
        Rule rule;
        SelectorParser selectors(t, 0, t.size(), 0);
        if (!selectors.list(rule.selectors)) return;
        parseDeclarationsInto(tokens_, begin, end, rule.declarations);
        if (!rule.declarations.empty()) {
            rule.media = media;
            rule.containers = containers_;
            rule.layer = layer_;
            out.rules.push_back(std::move(rule));
        }
        nestedRules(selector, begin, end, media, out, depth);
    }

    // "name (condition)". False for what's not of sizes (style(...)): never matched.
    bool pushContainer(std::vector<Token> t) {
        Rule::Container c;
        size_t i = 0;
        while (i < t.size() && t[i].type == TokenType::Whitespace) ++i;
        if (i < t.size() && t[i].type == TokenType::Ident && lower(t[i].text) != "not") {
            c.name = t[i].text;
            ++i;
        }
        c.condition.assign(t.begin() + static_cast<std::ptrdiff_t>(i), t.end());
        for (Token& k : c.condition) {
            if (k.type == TokenType::Function && (lower(k.text) == "style" || lower(k.text) == "scroll-state")) return false;
            if (k.type != TokenType::Ident) continue;
            std::string n = lower(k.text);
            for (const auto& [from, to] : {std::pair{"inline-size", "width"}, std::pair{"block-size", "height"}})
                if (const size_t at = n.find(from); at != std::string::npos) k.text = n.substr(0, at) + to;
        }
        containers_.push_back(std::move(c));
        return true;
    }
    std::vector<Rule::Container> containers_;
    uint16_t layer_ = 0;   // the @layer rules are in now (see Rule::layer)
    int anonymous_layers_ = 0;
    std::vector<Scope> scopes_;   // the @scope rules are in now, innermost last
    // The names in an @layer prelude ("a.b, c"), each with the enclosing layer's before it.
    std::vector<std::string> layerNames(const std::vector<Token>& prelude, const Stylesheet& sheet) const {
        std::vector<std::string> out;
        std::string cur;
        for (const Token& t : prelude) {
            if (t.type == TokenType::Ident) cur += t.text;
            else if (t.type == TokenType::Delim && t.text == ".") cur += '.';
            else if (t.type == TokenType::Comma) {
                if (!cur.empty()) out.push_back(cur);
                cur.clear();
            }
        }
        if (!cur.empty()) out.push_back(cur);
        if (layer_ && layer_ <= sheet.layer_names.size())
            for (std::string& n : out) n = sheet.layer_names[layer_ - 1] + "." + n;
        return out;
    }
    // A layer's place in the sheet's list (added if new): what Rule::layer holds.
    uint16_t layerIndex(Stylesheet& out, const std::string& name) {
        for (size_t i = 0; i < out.layer_names.size(); ++i)
            if (out.layer_names[i] == name) return static_cast<uint16_t>(i + 1);
        if (out.layer_names.size() >= 4000) return layer_;
        out.layer_names.push_back(name);
        return static_cast<uint16_t>(out.layer_names.size());
    }
    const std::vector<Token>& tokens_;
    std::string_view source_;
};

}  // namespace

std::vector<Token> tokenize(std::string_view css) { return Tokenizer(css).run(); }

std::vector<Declaration> parseDeclarations(std::string_view css) {
    const std::vector<Token> tokens = tokenize(css);
    std::vector<Declaration> out;
    parseDeclarationsInto(tokens, 0, tokens.size(), out);
    return out;
}

bool parseSelectorList(const std::vector<Token>& tokens, std::vector<ComplexSelector>& out) {
    return SelectorParser(tokens, 0, tokens.size(), 0).list(out);
}

Stylesheet parseStylesheet(std::string_view css) {
    const std::vector<Token> tokens = tokenize(css);
    Stylesheet out;
    std::vector<std::vector<Token>> media;
    SheetParser(tokens, css).parseRange(0, tokens.size(), media, out, 0);
    return out;
}

// ── Media queries ─────────────────────────────────────────────────────────────

namespace {

float lengthPx(const Token& t) {
    if (t.type == TokenType::Number) return static_cast<float>(t.number);
    if (t.type != TokenType::Dimension) return -1;
    const auto v = static_cast<float>(t.number);
    if (t.text == "px") return v;
    if (t.text == "em" || t.text == "rem") return v * 16.0f;
    if (t.text == "pt") return v * 96.0f / 72.0f;
    if (t.text == "in") return v * 96.0f;
    if (t.text == "cm") return v * 96.0f / 2.54f;
    return -1;
}

bool featureMatches(const std::string& name, const Token* value, const MediaContext& c) {
    const auto compare = [&](float actual) {
        if (!value) return true;
        const float want = lengthPx(*value);
        if (want < 0) return false;
        if (name.starts_with("min-")) return actual >= want;
        if (name.starts_with("max-")) return actual <= want;
        return actual == want;
    };
    if (name == "width" || name == "min-width" || name == "max-width" || name == "device-width" ||
        name == "min-device-width" || name == "max-device-width")
        return compare(c.width);
    if (name == "height" || name == "min-height" || name == "max-height" || name == "device-height" ||
        name == "min-device-height" || name == "max-device-height")
        return compare(c.height);
    const std::string v = value && value->type == TokenType::Ident ? lower(value->text) : "";
    if (name == "prefers-color-scheme") return v == "light";
    if (name == "prefers-reduced-motion") return v == "no-preference";
    if (name == "hover" || name == "any-hover") return v == "hover" || !value;
    if (name == "pointer" || name == "any-pointer") return v == "fine" || !value;
    if (name == "orientation") return v == (c.width >= c.height ? "landscape" : "portrait");
    if (name == "color") return true;
    return false;
}

}  // namespace

namespace {

// A length in a media query, which may be calc(): relative to no element, so an em is 16px.
class MediaLength {
public:
    MediaLength(const std::vector<Token>& t, size_t begin, size_t end) : t_(t), i_(begin), end_(end) {}

    bool read(float& out) {
        if (!sum(out, 0)) return false;
        ws();
        return i_ >= end_;
    }

private:
    void ws() {
        while (i_ < end_ && t_[i_].type == TokenType::Whitespace) ++i_;
    }
    bool delim(const char* d) {
        ws();
        if (i_ < end_ && t_[i_].type == TokenType::Delim && t_[i_].text == d) {
            ++i_;
            return true;
        }
        return false;
    }
    bool sum(float& out, int depth) {
        if (depth > 32 || !product(out, depth)) return false;
        while (true) {
            float next = 0;
            if (delim("+")) {
                if (!product(next, depth)) return false;
                out += next;
            } else if (delim("-")) {
                if (!product(next, depth)) return false;
                out -= next;
            } else {
                return true;
            }
        }
    }
    bool product(float& out, int depth) {
        if (!atom(out, depth)) return false;
        while (true) {
            float next = 0;
            if (delim("*")) {
                if (!atom(next, depth)) return false;
                out *= next;
            } else if (delim("/")) {
                if (!atom(next, depth) || next == 0) return false;
                out /= next;
            } else {
                return true;
            }
        }
    }
    bool atom(float& out, int depth) {
        ws();
        if (i_ >= end_) return false;
        const Token& t = t_[i_];
        if (t.type == TokenType::Number) {
            out = static_cast<float>(t.number);
            ++i_;
            return true;
        }
        if (t.type == TokenType::Dimension) {
            // lengthPx() takes negative for "unknown", so give it the size and put the sign back.
            Token size = t;
            size.number = std::abs(t.number);
            const float px = lengthPx(size);
            if (px < 0) return false;
            out = t.number < 0 ? -px : px;
            ++i_;
            return true;
        }
        if (t.type == TokenType::LeftParen || (t.type == TokenType::Function && lower(t.text) == "calc")) {
            ++i_;
            if (!sum(out, depth + 1)) return false;
            ws();
            if (i_ >= end_ || t_[i_].type != TokenType::RightParen) return false;
            ++i_;
            return true;
        }
        return false;
    }

    const std::vector<Token>& t_;
    size_t i_, end_;
};

// (width >= 40em), (400px < height <= 50rem). Only sizes can be compared like this.
bool rangeMatches(const std::vector<Token>& q, size_t begin, size_t end, const MediaContext& c, bool& ok) {
    struct Comparison {
        size_t at = 0, len = 0;
        char op = 0;
        bool equal = false;
    };
    std::vector<Comparison> ops;
    int nesting = 0;
    for (size_t i = begin; i < end; ++i) {
        const Token& t = q[i];
        if (t.type == TokenType::LeftParen || t.type == TokenType::Function) ++nesting;
        else if (t.type == TokenType::RightParen) --nesting;
        else if (nesting == 0 && t.type == TokenType::Delim && (t.text == "<" || t.text == ">" || t.text == "=")) {
            Comparison op{i, 1, t.text[0], t.text == "="};
            if (t.text != "=" && i + 1 < end && q[i + 1].type == TokenType::Delim && q[i + 1].text == "=") {
                op.equal = true;
                op.len = 2;
                ++i;
            }
            ops.push_back(op);
        }
    }
    if (ops.empty()) return false;
    ok = false;
    if (ops.size() > 2) return true;
    // One side at a time: a size, or the feature's current value.
    const auto side = [&](size_t from, size_t to, float& value, bool& is_feature) {
        while (from < to && q[from].type == TokenType::Whitespace) ++from;
        while (to > from && q[to - 1].type == TokenType::Whitespace) --to;
        if (to == from + 1 && q[from].type == TokenType::Ident) {
            const std::string name = lower(q[from].text);
            if (name == "width" || name == "device-width") value = c.width;
            else if (name == "height" || name == "device-height") value = c.height;
            else return false;
            is_feature = true;
            return true;
        }
        return MediaLength(q, from, to).read(value);
    };
    const auto compare = [](float a, const Comparison& op, float b) {
        if (op.op == '=') return a == b;
        if (op.op == '<') return op.equal ? a <= b : a < b;
        return op.equal ? a >= b : a > b;
    };
    float values[3] = {0, 0, 0};
    bool feature[3] = {false, false, false};
    if (!side(begin, ops[0].at, values[0], feature[0])) return true;
    const size_t after = ops[0].at + ops[0].len;
    if (!side(after, ops.size() == 2 ? ops[1].at : end, values[1], feature[1])) return true;
    if (ops.size() == 2 && !side(ops[1].at + ops[1].len, end, values[2], feature[2])) return true;
    if (feature[0] + feature[1] + feature[2] != 1) return true;
    ok = compare(values[0], ops[0], values[1]) && (ops.size() < 2 || compare(values[1], ops[1], values[2]));
    return true;
}

bool mediaMatchesAt(const std::vector<Token>& query, const MediaContext& context, int depth);

}  // namespace

bool mediaMatches(const std::vector<Token>& query, const MediaContext& context) { return mediaMatchesAt(query, context, 0); }

namespace {

bool mediaMatchesAt(const std::vector<Token>& query, const MediaContext& context, int depth) {
    if (depth > 32) return false;
    // A comma-separated list: any one that matches will do.
    bool any = false;
    bool saw_part = false;
    bool ok = true, negate = false, valid = true;
    const auto finish = [&] {
        if (saw_part && valid && (ok != negate)) any = true;
        ok = true;
        negate = false;
        valid = true;
        saw_part = false;
    };
    Stream s(query);
    while (!s.done()) {
        const Token& t = s.peek();
        if (t.type == TokenType::Comma) {
            s.take();
            finish();
        } else if (t.type == TokenType::Whitespace) {
            s.take();
        } else if (t.type == TokenType::Ident) {
            const std::string word = lower(t.text);
            s.take();
            saw_part = true;
            if (word == "not") negate = true;
            else if (word == "or") finish();
            else if (word == "only" || word == "and") {}
            else if (word == "all") {}
            else if (word == "screen") { if (context.print) ok = false; }
            else if (word == "print") { if (!context.print) ok = false; }
            else ok = false;   // speech, and the unknown
        } else if (t.type == TokenType::LeftParen) {
            const size_t open = s.pos();
            s.skipComponent();
            saw_part = true;
            size_t first = open + 1;
            const size_t inner_end = s.pos() > open + 1 ? s.pos() - 1 : open + 1;
            while (first < inner_end && query[first].type == TokenType::Whitespace) ++first;
            // Brackets around more conditions.
            if (first < inner_end && (query[first].type == TokenType::LeftParen ||
                                      (query[first].type == TokenType::Ident && lower(query[first].text) == "not"))) {
                if (!mediaMatchesAt(std::vector<Token>(query.begin() + static_cast<std::ptrdiff_t>(first), query.begin() + static_cast<std::ptrdiff_t>(inner_end)), context, depth + 1)) ok = false;
                continue;
            }
            bool in_range = true;
            if (rangeMatches(query, first, inner_end, context, in_range)) {
                if (!in_range) ok = false;
                continue;
            }
            std::string name;
            const Token* value = nullptr;
            Token computed;
            for (size_t i = open + 1; i + 1 < s.pos(); ++i) {
                const Token& inner = query[i];
                if (inner.type == TokenType::Whitespace || inner.type == TokenType::Colon) continue;
                if (name.empty() && inner.type == TokenType::Ident) name = lower(inner.text);
                else if (!value) {
                    value = &inner;
                    // (min-width: calc(...))
                    float px = 0;
                    if (inner.type == TokenType::Function && MediaLength(query, i, inner_end).read(px)) {
                        computed.type = TokenType::Number;
                        computed.number = px;
                        value = &computed;
                    }
                }
            }
            if (!featureMatches(name, value, context)) ok = false;
        } else {
            s.skipComponent();
            valid = false;   // syntax we don't read: "not all", per the spec
            saw_part = true;
        }
    }
    finish();
    return any || query.empty();
}

}  // namespace

// CSS.supports(): "(display: grid)", or a property and a value.
bool supportsCondition(std::string_view condition) {
    const std::vector<Token> tokens = tokenize(condition);
    return supportsMatches(tokens);
}

uint16_t propertyId(std::string_view name) {
    constexpr size_t kMaxIds = 4096;
    if (name.empty() || name.starts_with("--")) return 0;
    struct Hash {
        using is_transparent = void;
        size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
    };
    static std::mutex mutex;   // (sheets are parsed on more than one thread)
    static std::unordered_map<std::string, uint16_t, Hash, std::equal_to<>> ids;
    std::lock_guard<std::mutex> lock(mutex);
    if (const auto it = ids.find(name); it != ids.end()) return it->second;
    if (ids.size() + 1 >= kMaxIds) return 0;
    const auto id = static_cast<uint16_t>(ids.size() + 1);
    ids.emplace(std::string(name), id);
    return id;
}

}  // namespace fbx::xweb::css
