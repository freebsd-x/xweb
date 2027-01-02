// A page's scripts: our engine bound to the page's tree. window, document, Node and
// Element, events and their dispatch, timers and animation frames, as the DOM and HTML
// standards describe them, the parts pages use most first.

#include <atomic>
#include <unistd.h>
#include <cstdio>
#include "xweb/animation.h"
#include "xweb/focus.h"
#include "xweb/paint.h"
#include "xweb/picture.h"
#include "xweb/script.h"
#include "xweb/xml_parser.h"
#include "shared/web_identity.h"

#include "inline_style.h"
#include "style_check.h"
#include "script_impl.h"
#include "script_idb.h"

#include <set>

namespace fbx::xweb {

namespace {
std::atomic<uint32_t> g_language{0};   // the person's (setLanguage)
// The machine's time zone by name (Intl's default), read before any sandbox: TZ, else
// FreeBSD's /var/db/zoneinfo, else where /etc/localtime points.
const std::string g_local_zone = [] {
    std::string name;
    if (const char* tz = std::getenv("TZ"); tz && *tz) name = tz[0] == ':' ? tz + 1 : tz;
    if (name.empty())
        if (FILE* f = std::fopen("/var/db/zoneinfo", "r")) {
            char buf[128] = {};
            if (std::fgets(buf, sizeof buf, f)) name = buf;
            std::fclose(f);
        }
    if (name.empty()) {
        char buf[256] = {};
        const ssize_t n = ::readlink("/etc/localtime", buf, sizeof buf - 1);
        if (n > 0) {
            const std::string link(buf, static_cast<size_t>(n));
            if (const size_t at = link.find("zoneinfo/"); at != std::string::npos) name = link.substr(at + 9);
        }
    }
    while (!name.empty() && (name.back() == '\n' || name.back() == '\r' || name.back() == ' ')) name.pop_back();
    if (name.size() > 64 || name.find_first_of("\"\\<>") != std::string::npos) name.clear();
    return name;
}();
}  // namespace

extern const char* const kScriptPrelude;   // script_prelude.cc

namespace {

// innerText, roughly: the text as shown. What isn't shown (scripts, styles, templates,
// hidden elements) is left out; white space collapses; blocks and <br> break lines.
std::string renderedText(const Node* root) {
    if (!root) return {};
    static const std::set<std::string> skipped{"script", "style", "template", "noscript", "head", "title", "iframe", "object", "video", "audio", "canvas"};
    static const std::set<std::string> blocks{"address", "article", "aside", "blockquote", "dd", "details", "dialog", "div", "dl", "dt", "fieldset",
                                              "figcaption", "figure", "footer", "form", "header", "hgroup", "hr", "li", "main", "nav", "ol", "section",
                                              "summary", "table", "tr", "ul", "caption", "thead", "tbody", "tfoot", "center", "menu"};
    static const std::set<std::string> paragraphs{"p", "h1", "h2", "h3", "h4", "h5", "h6", "pre"};
    std::string out;
    int want_breaks = 0;   // line breaks owed before the next text
    const auto breakBefore = [&](int n) { if (!out.empty()) want_breaks = std::max(want_breaks, n); };
    const auto emit = [&](std::string_view text, bool pre) {
        for (const char c : text) {
            const bool space = !pre && (c == ' ' || c == '\n' || c == '\t' || c == '\r' || c == '\f');
            if (space) {
                if (!out.empty() && out.back() != ' ' && out.back() != '\n' && want_breaks == 0) out += ' ';
                continue;
            }
            if (want_breaks > 0) {
                while (!out.empty() && out.back() == ' ') out.pop_back();
                out.append(static_cast<size_t>(want_breaks), '\n');
                want_breaks = 0;
            }
            out += c;
        }
    };
    struct Item { const Node* n; bool closing; bool pre; };
    std::vector<Item> todo;
    for (auto it = root->children.rbegin(); it != root->children.rend(); ++it) todo.push_back({*it, false, root->isHtml("pre")});
    size_t steps = 0;
    while (!todo.empty() && ++steps < 2'000'000 && out.size() < (64u << 20)) {
        const Item item = todo.back();
        todo.pop_back();
        const Node* n = item.n;
        if (n->type == NodeType::Text) { emit(n->data, item.pre); continue; }
        if (!n->isElement()) continue;
        const std::string& tag = n->name;
        if (item.closing) {
            if (paragraphs.count(tag)) breakBefore(2);
            else if (blocks.count(tag)) breakBefore(1);
            else if (tag == "td" || tag == "th") emit("\t", true);
            continue;
        }
        if (n->ns == Namespace::Html && (skipped.count(tag) || n->attr("hidden"))) continue;
        if (tag == "br") {
            if (want_breaks == 0) out += '\n';
            continue;
        }
        if (paragraphs.count(tag)) breakBefore(2);
        else if (blocks.count(tag)) breakBefore(1);
        const bool pre = item.pre || tag == "pre" || tag == "textarea";
        todo.push_back({n, true, pre});
        for (auto it = n->children.rbegin(); it != n->children.rend(); ++it) todo.push_back({*it, false, pre});
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
    return out;
}

// Node's constants: node types, and compareDocumentPosition's bits.
constexpr std::pair<const char16_t*, int> kNodeConstants[] = {
    {u"ELEMENT_NODE", 1}, {u"ATTRIBUTE_NODE", 2}, {u"TEXT_NODE", 3}, {u"CDATA_SECTION_NODE", 4}, {u"ENTITY_REFERENCE_NODE", 5},
    {u"ENTITY_NODE", 6}, {u"PROCESSING_INSTRUCTION_NODE", 7}, {u"COMMENT_NODE", 8}, {u"DOCUMENT_NODE", 9}, {u"DOCUMENT_TYPE_NODE", 10},
    {u"DOCUMENT_FRAGMENT_NODE", 11}, {u"NOTATION_NODE", 12},
    {u"DOCUMENT_POSITION_DISCONNECTED", 1}, {u"DOCUMENT_POSITION_PRECEDING", 2}, {u"DOCUMENT_POSITION_FOLLOWING", 4},
    {u"DOCUMENT_POSITION_CONTAINS", 8}, {u"DOCUMENT_POSITION_CONTAINED_BY", 16}, {u"DOCUMENT_POSITION_IMPLEMENTATION_SPECIFIC", 32},
};

}  // namespace



// ── Node ──────────────────────────────────────────────────────────────────────

void PageScript::Impl::installNode() {
    Impl* self = this;
    Object* p = proto_node;
    accessor(p, u"nodeType", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisNode(t);
        switch (n->type) {
            case NodeType::Element: return Value::number(1);
            case NodeType::Text: return Value::number(3);
            case NodeType::Comment: return Value::number(8);
            case NodeType::Document: return Value::number(9);
            case NodeType::Doctype: return Value::number(10);
            case NodeType::Fragment: return Value::number(11);
        }
        return Value::number(1);
    });
    accessor(p, u"nodeName", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisNode(t);
        switch (n->type) {
            case NodeType::Element: return str(n->ns == Namespace::Html && !n->xml() ? upper(n->name) : n->name);
            case NodeType::Text: return str("#text");
            case NodeType::Comment: return str("#comment");
            case NodeType::Document: return str("#document");
            case NodeType::Fragment: return str("#document-fragment");
            default: return str(n->name);
        }
    });
    accessor(p, u"nodeValue", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisNode(t);
        return n->type == NodeType::Text || n->type == NodeType::Comment ? str(n->data) : Value::null();
    }, [self](Runtime& rt, const Value& t, Args a) {
        Node* n = self->thisNode(t);
        if (n->type == NodeType::Text || n->type == NodeType::Comment) self->setText(n, js::utf8(rt.toStringValue(arg(a, 0))));
        return Value::undefined();
    });
    accessor(p, u"textContent", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisNode(t);
        if (n->type == NodeType::Document) return Value::null();
        return str(n->isElement() || n->type == NodeType::Fragment ? n->textContent() : n->data);
    }, [self](Runtime& rt, const Value& t, Args a) {
        self->setText(self->thisNode(t), arg(a, 0).isNull() ? std::string{} : js::utf8(rt.toStringValue(arg(a, 0))));
        return Value::undefined();
    });
    accessor(p, u"parentNode", [self](Runtime&, const Value& t, Args) { return self->wrap(self->thisNode(t)->parent); });
    accessor(p, u"parentElement", [self](Runtime&, const Value& t, Args) {
        const Node* par = self->thisNode(t)->parent;
        return par && par->isElement() ? self->wrap(par) : Value::null();
    });
    accessor(p, u"childNodes", [self](Runtime&, const Value& t, Args) { return self->list(self->thisNode(t)->children); });
    accessor(p, u"firstChild", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisNode(t);
        return n->children.empty() ? Value::null() : self->wrap(n->children.front());
    });
    accessor(p, u"lastChild", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisNode(t);
        return n->children.empty() ? Value::null() : self->wrap(n->children.back());
    });
    const auto sibling = [self](int dir, bool elements) {
        return [self, dir, elements](Runtime&, const Value& t, Args) {
            const Node* n = self->thisNode(t);
            if (!n->parent) return Value::null();
            const auto& kids = n->parent->children;
            auto it = std::find(kids.begin(), kids.end(), n);
            while (true) {
                if (dir < 0) {
                    if (it == kids.begin()) return Value::null();
                    --it;
                } else {
                    ++it;
                    if (it == kids.end()) return Value::null();
                }
                if (!elements || (*it)->isElement()) return self->wrap(*it);
            }
        };
    };
    accessor(p, u"nextSibling", sibling(1, false));
    accessor(p, u"previousSibling", sibling(-1, false));
    accessor(p, u"ownerDocument", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisNode(t);
        if (n->type == NodeType::Document) return Value::null();
        const Node* root = Impl::rootOf(n);   // (in a blank frame, that one's document)
        return self->wrap(root->type == NodeType::Document ? const_cast<Node*>(root) : self->doc.root());
    });
    accessor(p, u"isConnected", [self](Runtime&, const Value& t, Args) { return Value::boolean(self->connected(self->thisNode(t))); });
    // Every node's base URL is its document's (remix.run's import maps read a <script>'s).
    accessor(p, u"baseURI", [self](Runtime&, const Value&, Args) { return str(self->host.base); });
    method(p, u"hasChildNodes", 0, [self](Runtime&, const Value& t, Args) { return Value::boolean(!self->thisNode(t)->children.empty()); });
    method(p, u"appendChild", 1, [self](Runtime& rt, const Value& t, Args a) {
        Node* c = self->node(arg(a, 0));
        if (!c) rt.throwError("TypeError", "appendChild needs a node");
        self->insert(self->thisNode(t), c, nullptr);
        return arg(a, 0);
    });
    method(p, u"insertBefore", 2, [self](Runtime& rt, const Value& t, Args a) {
        Node* c = self->node(arg(a, 0));
        if (!c) rt.throwError("TypeError", "insertBefore needs a node");
        self->insert(self->thisNode(t), c, self->node(arg(a, 1)));
        return arg(a, 0);
    });
    method(p, u"removeChild", 1, [self](Runtime& rt, const Value& t, Args a) {
        Node* c = self->node(arg(a, 0));
        if (!c || c->parent != self->thisNode(t)) domError(rt, "NotFoundError", "not a child of this node");
        self->detach(c);
        return arg(a, 0);
    });
    method(p, u"replaceChild", 2, [self](Runtime& rt, const Value& t, Args a) {
        Node* parent = self->thisNode(t);
        Node* fresh = self->node(arg(a, 0));
        Node* old = self->node(arg(a, 1));
        if (!fresh || !old || old->parent != parent) domError(rt, "NotFoundError", "not a child of this node");
        if (fresh != old) {
            self->insert(parent, fresh, old);
            self->detach(old);
        }
        return arg(a, 1);
    });
    method(p, u"cloneNode", 1, [self](Runtime& rt, const Value& t, Args a) {
        const Node* n = self->thisNode(t);
        Node* made = self->clone(n, rt.toBoolean(arg(a, 0)));
        if (!self->inert(n)) self->upgradeMade(made);   // (a <template>'s contents' copy is as inert)
        return self->wrap(made);
    });
    // The same kind, name, attributes (in any order), text, and children, all the way down.
    method(p, u"isEqualNode", 1, [self](Runtime&, const Value& t, Args a) {
        const Node* x = self->thisNode(t);
        const Node* y = self->node(arg(a, 0));
        if (!y) return Value::boolean(false);
        std::vector<std::pair<const Node*, const Node*>> todo{{x, y}};
        size_t seen = 0;
        while (!todo.empty()) {
            if (++seen > 1'000'000) return Value::boolean(false);
            const auto [m, n] = todo.back();
            todo.pop_back();
            if (m->type != n->type || m->ns != n->ns || m->name != n->name || m->data != n->data) return Value::boolean(false);
            if (m->attrs.size() != n->attrs.size() || m->children.size() != n->children.size()) return Value::boolean(false);
            for (const Attribute& at : m->attrs) {
                const std::string* other = n->attr(at.name);
                if (!other || *other != at.value) return Value::boolean(false);
            }
            for (size_t i = 0; i < m->children.size(); ++i) todo.emplace_back(m->children[i], n->children[i]);
        }
        return Value::boolean(true);
    });
    method(p, u"isSameNode", 1, [self](Runtime&, const Value& t, Args a) {
        return Value::boolean(self->node(arg(a, 0)) == self->thisNode(t));
    });
    method(p, u"contains", 1, [self](Runtime&, const Value& t, Args a) {
        const Node* n = self->thisNode(t);
        for (const Node* c = self->node(arg(a, 0)); c; c = c->parent)
            if (c == n) return Value::boolean(true);
        return Value::boolean(false);
    });
    // Where another node is from this one: the DOCUMENT_POSITION_* bits.
    method(p, u"compareDocumentPosition", 1, [self](Runtime& rt, const Value& t, Args a) {
        const Node* me = self->thisNode(t);
        const Node* other = self->node(arg(a, 0));
        if (!other) rt.throwError("TypeError", "compareDocumentPosition needs a node");
        if (other == me) return Value::number(0);
        std::vector<const Node*> mine, theirs;   // root first
        for (const Node* n = me; n; n = n->parent) mine.insert(mine.begin(), n);
        for (const Node* n = other; n; n = n->parent) theirs.insert(theirs.begin(), n);
        if (mine.front() != theirs.front()) return Value::number(1 | 32 | (me < other ? 4 : 2));
        size_t i = 0;
        while (i < mine.size() && i < theirs.size() && mine[i] == theirs[i]) ++i;
        if (i == mine.size()) return Value::number(16 | 4);    // it's inside me: contained, following
        if (i == theirs.size()) return Value::number(8 | 2);   // I'm inside it: contains, preceding
        const auto& kids = mine[i - 1]->children;
        const auto mine_at = std::find(kids.begin(), kids.end(), mine[i]);
        const auto theirs_at = std::find(kids.begin(), kids.end(), theirs[i]);
        return Value::number(theirs_at < mine_at ? 2 : 4);
    });
    method(p, u"getRootNode", 0, [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisNode(t);
        while (n->parent) n = n->parent;
        return self->wrap(n);
    });
    method(p, u"normalize", 0, [](Runtime&, const Value&, Args) { return Value::undefined(); });
    for (auto [name, value] : kNodeConstants) rt.put(p, name, Value::number(value), 0);
    // Text and comments: data and length.
    accessor(proto_text, u"data", [self](Runtime&, const Value& t, Args) { return str(self->thisNode(t)->data); },
             [self](Runtime& rt, const Value& t, Args a) {
                 self->setText(self->thisNode(t), js::utf8(rt.toStringValue(arg(a, 0))));
                 return Value::undefined();
             });
    accessor(proto_text, u"length", [self](Runtime&, const Value& t, Args) { return Value::number(static_cast<double>(js::utf16(self->thisNode(t)->data).size())); });
    accessor(proto_text, u"wholeText", [self](Runtime&, const Value& t, Args) { return str(self->thisNode(t)->data); });
    // ChildNode and ParentNode, for elements, text and fragments alike.
    const auto toNodes = [self](Runtime& rt, Args a) {
        std::vector<Node*> out;
        for (const Value& v : a) {
            if (Node* n = self->node(v)) {
                out.push_back(n);
            } else {
                Node* tn = self->doc.make(NodeType::Text);
                tn->data = js::utf8(rt.toStringValue(v));
                out.push_back(tn);
            }
        }
        return out;
    };
    for (Object* o : {proto_node}) {
        method(o, u"remove", 0, [self](Runtime&, const Value& t, Args) {
            self->detach(self->thisNode(t));
            return Value::undefined();
        });
        method(o, u"before", 0, [self, toNodes](Runtime& rt, const Value& t, Args a) {
            Node* n = self->thisNode(t);
            if (!n->parent) return Value::undefined();
            for (Node* x : toNodes(rt, a)) self->insert(n->parent, x, n);
            return Value::undefined();
        });
        method(o, u"after", 0, [self, toNodes](Runtime& rt, const Value& t, Args a) {
            Node* n = self->thisNode(t);
            if (!n->parent) return Value::undefined();
            Node* parent = n->parent;
            auto it = std::find(parent->children.begin(), parent->children.end(), n);
            Node* next = (it + 1) == parent->children.end() ? nullptr : *(it + 1);
            for (Node* x : toNodes(rt, a)) self->insert(parent, x, next);
            return Value::undefined();
        });
        method(o, u"replaceWith", 0, [self, toNodes](Runtime& rt, const Value& t, Args a) {
            Node* n = self->thisNode(t);
            if (!n->parent) return Value::undefined();
            Node* parent = n->parent;
            for (Node* x : toNodes(rt, a)) self->insert(parent, x, n);
            self->detach(n);
            return Value::undefined();
        });
        method(o, u"append", 0, [self, toNodes](Runtime& rt, const Value& t, Args a) {
            Node* n = self->thisNode(t);
            for (Node* x : toNodes(rt, a)) self->insert(n, x, nullptr);
            return Value::undefined();
        });
        method(o, u"prepend", 0, [self, toNodes](Runtime& rt, const Value& t, Args a) {
            Node* n = self->thisNode(t);
            Node* first = n->children.empty() ? nullptr : n->children.front();
            for (Node* x : toNodes(rt, a)) self->insert(n, x, first);
            return Value::undefined();
        });
        method(o, u"replaceChildren", 0, [self, toNodes](Runtime& rt, const Value& t, Args a) {
            Node* n = self->thisNode(t);
            while (!n->children.empty()) self->detach(n->children.back());
            for (Node* x : toNodes(rt, a)) self->insert(n, x, nullptr);
            return Value::undefined();
        });
        accessor(o, u"children", [self](Runtime&, const Value& t, Args) {
            std::vector<Node*> out;
            for (Node* c : self->thisNode(t)->children)
                if (c->isElement()) out.push_back(c);
            return self->list(out);
        });
        accessor(o, u"childElementCount", [self](Runtime&, const Value& t, Args) {
            const auto& k = self->thisNode(t)->children;
            return Value::number(static_cast<double>(std::count_if(k.begin(), k.end(), [](const Node* c) { return c->isElement(); })));
        });
        accessor(o, u"firstElementChild", [self](Runtime&, const Value& t, Args) {
            for (Node* c : self->thisNode(t)->children)
                if (c->isElement()) return self->wrap(c);
            return Value::null();
        });
        accessor(o, u"lastElementChild", [self](Runtime&, const Value& t, Args) {
            const auto& k = self->thisNode(t)->children;
            for (auto it = k.rbegin(); it != k.rend(); ++it)
                if ((*it)->isElement()) return self->wrap(*it);
            return Value::null();
        });
        accessor(o, u"nextElementSibling", sibling(1, true));
        accessor(o, u"previousElementSibling", sibling(-1, true));
        method(o, u"querySelector", 1, [self](Runtime& rt, const Value& t, Args a) {
            const auto sel = parseSelectors(js::utf8(rt.toStringValue(arg(a, 0))));
            if (!sel) domError(rt, "SyntaxError", "'" + js::utf8(rt.toStringValue(arg(a, 0))) + "' isn't a valid selector");
            const auto found = querySelectorAll(self->thisNode(t), *sel, true);
            return found.empty() ? Value::null() : self->wrap(found[0]);
        });
        method(o, u"querySelectorAll", 1, [self](Runtime& rt, const Value& t, Args a) {
            const auto sel = parseSelectors(js::utf8(rt.toStringValue(arg(a, 0))));
            if (!sel) domError(rt, "SyntaxError", "'" + js::utf8(rt.toStringValue(arg(a, 0))) + "' isn't a valid selector");
            return self->list(querySelectorAll(self->thisNode(t), *sel));
        });
        const auto byWalk = [self](std::function<bool(const Node*, const std::string&)> keep) {
            return [self, keep](Runtime& rt, const Value& t, Args a) {
                const std::string want = js::utf8(rt.toStringValue(arg(a, 0)));
                std::vector<Node*> out;
                std::vector<Node*> todo(self->thisNode(t)->children.rbegin(), self->thisNode(t)->children.rend());
                while (!todo.empty()) {
                    Node* n = todo.back();
                    todo.pop_back();
                    if (n->isElement() && keep(n, want)) out.push_back(n);
                    todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
                }
                return self->list(out);
            };
        };
        method(o, u"getElementsByTagName", 1, byWalk([](const Node* n, const std::string& w) { return w == "*" || n->name == (n->xml() ? w : lower(w)); }));
        method(o, u"getElementsByTagNameNS", 2, [self](Runtime& rt, const Value& t, Args a) {
            const Value nsv = arg(a, 0);
            const std::string ns = nsv.isNullish() ? std::string() : js::utf8(rt.toStringValue(nsv));
            const std::string local = js::utf8(rt.toStringValue(arg(a, 1)));
            const auto uriOf = [](const Node* n) -> std::string {
                if (n->xml()) return n->xml()->uri;
                return n->ns == Namespace::Svg ? "http://www.w3.org/2000/svg" : n->ns == Namespace::MathMl ? "http://www.w3.org/1998/Math/MathML" : "http://www.w3.org/1999/xhtml";
            };
            std::vector<Node*> out;
            std::vector<Node*> todo(self->thisNode(t)->children.rbegin(), self->thisNode(t)->children.rend());
            while (!todo.empty()) {
                Node* n = todo.back();
                todo.pop_back();
                if (n->isElement() && (ns == "*" || uriOf(n) == ns) && (local == "*" || (n->xml() ? n->xml()->local : n->name) == local)) out.push_back(n);
                todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
            }
            return self->list(out);
        });
        method(o, u"getElementsByClassName", 1, byWalk([](const Node* n, const std::string& w) {
            const std::string* c = n->attr("class");
            if (!c) return false;
            // Every class asked for.
            size_t i = 0;
            while (i < w.size()) {
                while (i < w.size() && w[i] == ' ') ++i;
                const size_t b = i;
                while (i < w.size() && w[i] != ' ') ++i;
                if (i == b) break;
                const std::string one = w.substr(b, i - b);
                const std::string padded = " " + *c + " ";
                if (padded.find(" " + one + " ") == std::string::npos) return false;
            }
            return true;
        }));
    }
}

// ── Element ───────────────────────────────────────────────────────────────────

void PageScript::Impl::installElement() {
    Impl* self = this;
    Object* p = proto_element;
    accessor(p, u"tagName", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisElement(t);
        return str(n->ns == Namespace::Html && !n->xml() ? upper(n->name) : n->name);
    });
    accessor(p, u"localName", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisElement(t);
        return str(n->xml() ? n->xml()->local : n->name);
    });
    accessor(p, u"namespaceURI", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisElement(t);
        if (n->xml()) return n->xml()->uri.empty() ? Value::null() : str(n->xml()->uri);
        switch (n->ns) {
            case Namespace::Svg: return str("http://www.w3.org/2000/svg");
            case Namespace::MathMl: return str("http://www.w3.org/1998/Math/MathML");
            default: return str("http://www.w3.org/1999/xhtml");
        }
    });
    accessor(p, u"prefix", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisElement(t);
        return n->xml() && !n->xml()->prefix.empty() ? str(n->xml()->prefix) : Value::null();
    });
    // Attributes reflected as properties.
    for (const char16_t* name : {u"id", u"title", u"lang", u"name", u"placeholder", u"alt", u"rel", u"target", u"role", u"slot"}) {
        const std::string a = js::utf8(name);
        accessor(p, name, [self, a](Runtime&, const Value& t, Args) { return str(self->attr(self->thisElement(t), a.c_str())); },
                 [self, a](Runtime& rt, const Value& t, Args v) {
                     self->setAttr(self->thisElement(t), a, js::utf8(rt.toStringValue(arg(v, 0))));
                     return Value::undefined();
                 });
    }
    // More of them, where the property's name isn't the attribute's.
    for (auto [prop, attr_name] : std::initializer_list<std::pair<const char16_t*, const char*>>{
             {u"hreflang", "hreflang"}, {u"media", "media"}, {u"download", "download"}, {u"ping", "ping"}, {u"integrity", "integrity"},
             {u"as", "as"}, {u"sizes", "sizes"}, {u"srcset", "srcset"}, {u"charset", "charset"}, {u"accept", "accept"},
             {u"autocomplete", "autocomplete"}, {u"pattern", "pattern"}, {u"wrap", "wrap"}, {u"headers", "headers"}, {u"scope", "scope"},
             {u"abbr", "abbr"}, {u"accessKey", "accesskey"}, {u"enterKeyHint", "enterkeyhint"}, {u"inputMode", "inputmode"},
             {u"referrerPolicy", "referrerpolicy"}, 
             {u"nonce", "nonce"}, {u"content", "content"}, {u"httpEquiv", "http-equiv"}, {u"dateTime", "datetime"}, {u"cite", "cite"}}) {
        const std::string a = attr_name;
        accessor(p, prop, [self, a](Runtime&, const Value& t, Args) { return str(self->attr(self->thisElement(t), a.c_str())); },
                 [self, a](Runtime& rt, const Value& t, Args v) {
                     self->setAttr(self->thisElement(t), a, js::utf8(rt.toStringValue(arg(v, 0))));
                     return Value::undefined();
                 });
    }
    // Those with a few words to choose from: the word in small letters, or what it is without one.
    struct Words { const char16_t* prop; const char* attr; std::vector<std::string_view> known; const char* none; };
    for (const Words& w : std::initializer_list<Words>{{u"dir", "dir", {"ltr", "rtl", "auto"}, ""}, {u"decoding", "decoding", {"sync", "async", "auto"}, "auto"},
                                                       {u"loading", "loading", {"lazy", "eager"}, "eager"}, {u"fetchPriority", "fetchpriority", {"high", "low", "auto"}, "auto"}})
        accessor(p, w.prop, [self, w](Runtime&, const Value& t, Args) {
            const std::string said = lower(self->attr(self->thisElement(t), w.attr));
            return str(std::ranges::find(w.known, std::string_view(said)) != w.known.end() ? said : w.none);
        }, [self, w](Runtime& rt, const Value& t, Args v) {
            self->setAttr(self->thisElement(t), w.attr, js::utf8(rt.toStringValue(arg(v, 0))));
            return Value::undefined();
        });
    // crossOrigin: null when the attribute's absent.
    accessor(p, u"crossOrigin", [self](Runtime&, const Value& t, Args) {
        const std::string* v = self->thisElement(t)->attr("crossorigin");
        return v ? str(*v == "use-credentials" ? "use-credentials" : "anonymous") : Value::null();
    }, [self](Runtime& rt, const Value& t, Args v) {
        if (arg(v, 0).isNull()) self->removeAttr(self->thisElement(t), "crossorigin");
        else self->setAttr(self->thisElement(t), "crossorigin", js::utf8(rt.toStringValue(arg(v, 0))));
        return Value::undefined();
    });
    accessor(p, u"className", [self](Runtime&, const Value& t, Args) { return str(self->attr(self->thisElement(t), "class")); },
             [self](Runtime& rt, const Value& t, Args v) {
                 self->setAttr(self->thisElement(t), "class", js::utf8(rt.toStringValue(arg(v, 0))));
                 return Value::undefined();
             });
    // (noModule: what pages ask to tell whether modules run; without it, 11st.co.kr took
    // its SystemJS fallback and was a blank page.)
    for (const char16_t* name : {u"hidden", u"disabled", u"required", u"readOnly", u"multiple", u"autofocus", u"noModule", u"defer"}) {
        const std::string a = lower(js::utf8(name));
        accessor(p, name, [self, a](Runtime&, const Value& t, Args) { return Value::boolean(self->thisElement(t)->attr(a) != nullptr); },
                 [self, a](Runtime& rt, const Value& t, Args v) {
                     if (rt.toBoolean(arg(v, 0))) self->setAttr(self->thisElement(t), a, "");
                     else self->removeAttr(self->thisElement(t), a);
                     return Value::undefined();
                 });
    }
    // async: one a script makes is, until it says otherwise. (What Google's gpt.js asks of
    // its own element: undefined, it wrote the next script into the page, which waited.)
    accessor(p, u"async", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisElement(t);
        return Value::boolean(n->attr("async") || (n->isHtml("script") && !self->in_order.count(n)));
    }, [self](Runtime& rt, const Value& t, Args v) {
        Node* n = self->thisElement(t);
        self->in_order.insert(n);
        if (rt.toBoolean(arg(v, 0))) self->setAttr(n, "async", "");
        else self->removeAttr(n, "async");
        return Value::undefined();
    });
    for (const char16_t* name : {u"href", u"src", u"action"}) {
        const std::string a = js::utf8(name);
        accessor(p, name, [self, a](Runtime&, const Value& t, Args) {
            const std::string* v = self->thisElement(t)->attr(a);
            // (A form without one goes to the page itself.)
            if (a == "action" && (!v || v->empty()) && self->thisElement(t)->isHtml("form")) return str(self->host.url);
            return v ? str(resolveUrl(self->host.base, *v)) : str("");
        }, [self, a](Runtime& rt, const Value& t, Args v) {
            self->setAttr(self->thisElement(t), a, js::utf8(rt.toStringValue(arg(v, 0))));
            return Value::undefined();
        });
    }
    // An attribute name as the element has it: lower-cased on HTML elements only (an SVG's
    // viewBox stays viewBox: YouTube's icons were given a second, lower-case one).
    const auto attrName = [](const Node* el, std::string name) { return el->ns == Namespace::Html && !el->xml() ? lower(name) : name; };
    // The *NS forms: by the local part of the name (the namespace a prefix stands for isn't
    // kept on attributes; xlink:href and plain href are told apart by name).
    const auto byLocal = [](const Node* el, const std::string& local) -> const Attribute* {
        for (const Attribute& at : el->attrs)
            if (at.name == local || (at.name.size() > local.size() && at.name.ends_with(local) && at.name[at.name.size() - local.size() - 1] == ':')) return &at;
        return nullptr;
    };
    method(p, u"getAttributeNS", 2, [self, byLocal](Runtime& rt, const Value& t, Args a) {
        const Attribute* at = byLocal(self->thisElement(t), js::utf8(rt.toStringValue(arg(a, 1))));
        return at ? str(at->value) : Value::null();
    });
    method(p, u"hasAttributeNS", 2, [self, byLocal](Runtime& rt, const Value& t, Args a) {
        return Value::boolean(byLocal(self->thisElement(t), js::utf8(rt.toStringValue(arg(a, 1)))) != nullptr);
    });
    method(p, u"setAttributeNS", 3, [self, byLocal](Runtime& rt, const Value& t, Args a) {
        Node* el = self->thisElement(t);
        const std::string qname = js::utf8(rt.toStringValue(arg(a, 1)));
        const size_t colon = qname.find(':');
        const Attribute* old = byLocal(el, colon == std::string::npos ? qname : qname.substr(colon + 1));
        self->setAttr(el, old ? old->name : qname, js::utf8(rt.toStringValue(arg(a, 2))));
        return Value::undefined();
    });
    method(p, u"removeAttributeNS", 2, [self, byLocal](Runtime& rt, const Value& t, Args a) {
        Node* el = self->thisElement(t);
        if (const Attribute* at = byLocal(el, js::utf8(rt.toStringValue(arg(a, 1))))) self->removeAttr(el, std::string(at->name));
        return Value::undefined();
    });
    method(p, u"getAttribute", 1, [self, attrName](Runtime& rt, const Value& t, Args a) {
        const Node* el = self->thisElement(t);
        const std::string* v = el->attr(attrName(el, js::utf8(rt.toStringValue(arg(a, 0)))));
        return v ? str(*v) : Value::null();
    });
    method(p, u"setAttribute", 2, [self, attrName](Runtime& rt, const Value& t, Args a) {
        Node* el = self->thisElement(t);
        const std::string name = attrName(el, js::utf8(rt.toStringValue(arg(a, 0))));
        if (name.empty() || name.find_first_of(" \t\n\r\f/=>") != std::string::npos) domError(rt, "InvalidCharacterError", "'" + name + "' isn't an attribute's name");
        self->setAttr(el, name, js::utf8(rt.toStringValue(arg(a, 1))));
        return Value::undefined();
    });
    method(p, u"removeAttribute", 1, [self, attrName](Runtime& rt, const Value& t, Args a) {
        Node* el = self->thisElement(t);
        self->removeAttr(el, attrName(el, js::utf8(rt.toStringValue(arg(a, 0)))));
        return Value::undefined();
    });
    method(p, u"hasAttribute", 1, [self, attrName](Runtime& rt, const Value& t, Args a) {
        const Node* el = self->thisElement(t);
        return Value::boolean(el->attr(attrName(el, js::utf8(rt.toStringValue(arg(a, 0))))) != nullptr);
    });
    method(p, u"toggleAttribute", 1, [self, attrName](Runtime& rt, const Value& t, Args a) {
        Node* n = self->thisElement(t);
        const std::string name = attrName(n, js::utf8(rt.toStringValue(arg(a, 0))));
        const bool on = a.size() > 1 ? rt.toBoolean(a[1]) : !n->attr(name);
        if (on) { if (!n->attr(name)) self->setAttr(n, name, ""); }
        else self->removeAttr(n, name);
        return Value::boolean(on);
    });
    method(p, u"getAttributeNames", 0, [self](Runtime& rt, const Value& t, Args) {
        std::vector<Value> out;
        for (const auto& at : self->thisElement(t)->attrs) out.push_back(str(at.name));
        return Value::object(rt.newArray(std::move(out)));
    });
    accessor(p, u"attributes", [self](Runtime&, const Value& t, Args) {
        // A NamedNodeMap: Attr objects by index and by name, the same map and the same Attr
        // for an attribute each time (el.attributes === el.attributes), kept up to date as
        // they change (React empties one with while (attrs.length) removeAttributeNode(attrs[0])).
        return Value::object(self->syncAttrMap(self->thisElement(t)));
    });
    accessor(p, u"dataset", [self](Runtime& rt, const Value& t, Args) {
        // A copy of the data-* attributes: reading works; writing goes nowhere yet.
        Object* o = rt.newObject();
        for (const auto& at : self->thisElement(t)->attrs)
            if (at.name.starts_with("data-")) rt.put(o, js::utf16(camelName(at.name.substr(5))), str(at.value), js::kDefaultFlags);
        return Value::object(o);
    });
    accessor(p, u"innerHTML", [self](Runtime&, const Value& t, Args) { return str(serializeChildren(*self->thisElement(t))); },
             [self](Runtime& rt, const Value& t, Args a) {
                 self->setInnerHtml(self->thisElement(t), js::utf8(rt.toStringValue(arg(a, 0))));
                 return Value::undefined();
             });
    accessor(p, u"outerHTML", [self](Runtime&, const Value& t, Args) { return str(self->outerHtml(self->thisElement(t))); });
    accessor(p, u"innerText", [self](Runtime&, const Value& t, Args) { return str(renderedText(self->thisElement(t))); },
             [self](Runtime& rt, const Value& t, Args a) {
                 // (Its line ends are lines there, too: a <br> each.)
                 Node* n = self->thisElement(t);
                 const std::string text = js::utf8(rt.toStringValue(arg(a, 0)));
                 if (text.find_first_of("\r\n") == std::string::npos) {
                     self->setText(n, text);
                     return Value::undefined();
                 }
                 std::string html;
                 for (size_t i = 0; i < text.size(); ++i) {
                     const char c = text[i];
                     if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
                     if (c == '\r' || c == '\n') html += "<br>";
                     else if (c == '<') html += "&lt;";
                     else if (c == '&') html += "&amp;";
                     else html += c;
                 }
                 self->setInnerHtml(n, html);
                 return Value::undefined();
             });
    method(p, u"insertAdjacentHTML", 2, [self](Runtime& rt, const Value& t, Args a) {
        Node* n = self->thisElement(t);
        const std::string where = lower(js::utf8(rt.toStringValue(arg(a, 0))));
        // In the context of what it goes into: the element, or its parent beside it.
        const Node* context = where == "beforebegin" || where == "afterend" ? n->parent : n;
        auto frag = Impl::parseFragmentIn(js::utf8(rt.toStringValue(arg(a, 1))), context);
        std::vector<Node*> made;
        if (const Node* holder = frag->documentElement())
            for (const Node* c : holder->children) made.push_back(self->clone(c, true));
        Node* parent = where == "beforebegin" || where == "afterend" ? n->parent : n;
        if (!parent) return Value::undefined();
        Node* before = nullptr;
        if (where == "beforebegin") before = n;
        else if (where == "afterbegin") before = n->children.empty() ? nullptr : n->children.front();
        else if (where == "afterend") {
            auto it = std::find(parent->children.begin(), parent->children.end(), n);
            before = (it + 1) == parent->children.end() ? nullptr : *(it + 1);
        }
        for (Node* m : made) self->insert(parent, m, before);
        if (!self->inert(parent))
            for (Node* m : made) self->upgradeMade(m);
        return Value::undefined();
    });
    method(p, u"matches", 1, [self](Runtime& rt, const Value& t, Args a) {
        const auto sel = parseSelectors(js::utf8(rt.toStringValue(arg(a, 0))));
        if (!sel) domError(rt, "SyntaxError", "invalid selector");
        return Value::boolean(matchesSelectors(self->thisElement(t), *sel));
    });
    method(p, u"closest", 1, [self](Runtime& rt, const Value& t, Args a) {
        const auto sel = parseSelectors(js::utf8(rt.toStringValue(arg(a, 0))));
        if (!sel) domError(rt, "SyntaxError", "invalid selector");
        for (const Node* n = self->thisElement(t); n && n->isElement(); n = n->parent)
            if (matchesSelectors(n, *sel)) return self->wrap(n);
        return Value::null();
    });
    // Geometry, from the last layout.
    const auto rectOf = [self](const Value& t) {
        const Node* n = self->thisElement(t);
        ElementRect r;
        if (self->host.rect)
            if (auto got = self->host.rect(n)) r = *got;
        return r;
    };
    // As laid out, the transforms it's in aside: offsets and client sizes are (Swiper's
    // slides, scaled down in a coverflow, measured scaled).
    const auto layoutOf = [rectOf](const Value& t) {
        const ElementRect r = rectOf(t);
        return r.lw < 0 ? r : ElementRect{r.lx, r.ly, r.lw, r.lh};
    };
    method(p, u"getBoundingClientRect", 0, [self, rectOf](Runtime& rt, const Value& t, Args) {
        const ElementRect r = rectOf(t);
        const auto [sx, sy] = self->scrolledAt(self->thisElement(t));
        Object* o = rt.newObject(self->proto_rect);
        rt.put(o, u"x", Value::number(r.x - sx), js::kDefaultFlags);
        rt.put(o, u"y", Value::number(r.y - sy), js::kDefaultFlags);
        rt.put(o, u"left", Value::number(r.x - sx), js::kDefaultFlags);
        rt.put(o, u"top", Value::number(r.y - sy), js::kDefaultFlags);
        rt.put(o, u"width", Value::number(r.w), js::kDefaultFlags);
        rt.put(o, u"height", Value::number(r.h), js::kDefaultFlags);
        rt.put(o, u"right", Value::number(r.x - sx + r.w), js::kDefaultFlags);
        rt.put(o, u"bottom", Value::number(r.y - sy + r.h), js::kDefaultFlags);
        return Value::object(o);
    });
    // __xwebRectAsLaidOut(element): its box in the viewport by the last layout, as
    // getBoundingClientRect's (not laid out again for it), or null if it had none.
    method(rt.global(), u"__xwebRectAsLaidOut", 1, [self](Runtime& rt, const Value&, Args a) {
        const Value v = arg(a, 0);
        Node* n = v.isObject() ? self->node(v) : nullptr;
        if (!n || !n->isElement()) return Value::null();
        const auto& get = self->host.rect_as_laid_out ? self->host.rect_as_laid_out : self->host.rect;
        if (!get) return Value::null();
        const std::optional<ElementRect> got = get(n);
        if (!got) return Value::null();
        const ElementRect& r = *got;
        const auto [sx, sy] = self->scrolledAt(n);
        Object* o = rt.newObject();
        rt.put(o, u"x", Value::number(r.x - sx), js::kDefaultFlags);
        rt.put(o, u"y", Value::number(r.y - sy), js::kDefaultFlags);
        rt.put(o, u"left", Value::number(r.x - sx), js::kDefaultFlags);
        rt.put(o, u"top", Value::number(r.y - sy), js::kDefaultFlags);
        rt.put(o, u"width", Value::number(r.w), js::kDefaultFlags);
        rt.put(o, u"height", Value::number(r.h), js::kDefaultFlags);
        rt.put(o, u"right", Value::number(r.x - sx + r.w), js::kDefaultFlags);
        rt.put(o, u"bottom", Value::number(r.y - sy + r.h), js::kDefaultFlags);
        return Value::object(o);
    });
    // __xwebObserving(look): what to call after a layout. __xwebObserving(bool): whether to.
    method(rt.global(), u"__xwebObserving", 1, [self](Runtime& rt, const Value&, Args a) {
        self->looking = false;
        if (rt.isCallable(arg(a, 0))) self->look_again = arg(a, 0);
        else self->observing = rt.toBoolean(arg(a, 0));
        return Value::undefined();
    });
    const auto asLaidOut = [self](const Node* n) -> std::optional<ElementRect> {
        const auto& get = self->host.rect_as_laid_out ? self->host.rect_as_laid_out : self->host.rect;
        return get ? get(n) : std::nullopt;
    };
    // __xwebSizeAsLaidOut(element, w, h): [width, height] of its border box by the last
    // layout, transforms aside; null if that's what it was.
    method(rt.global(), u"__xwebSizeAsLaidOut", 3, [self, asLaidOut](Runtime& rt, const Value&, Args a) {
        const Node* n = arg(a, 0).isObject() ? self->node(arg(a, 0)) : nullptr;
        if (!n || !n->isElement()) return Value::null();
        const ElementRect r = asLaidOut(n).value_or(ElementRect{});
        const double w = r.lw < 0 ? r.w : r.lw, h = r.lw < 0 ? r.h : r.lh;
        if (w == rt.toNumber(arg(a, 1)) && h == rt.toNumber(arg(a, 2))) return Value::null();
        return Value::object(rt.newArray({Value::number(w), Value::number(h)}));
    });
    // __xwebCrossing(element, root element or null, whole, margins: top, right, bottom, left, then
    // which of those are of a hundred): how much of it's in view by the last layout, 0 to 1,
    // or -1: it isn't. `whole`: [that, and in the viewport what of it is seen, and the root's
    // box], each x, y, width, height.
    method(rt.global(), u"__xwebCrossing", 3, [self, asLaidOut](Runtime& rt, const Value&, Args a) {
        const Node* n = arg(a, 0).isObject() ? self->node(arg(a, 0)) : nullptr;
        const Node* root = arg(a, 1).isObject() ? self->node(arg(a, 1)) : nullptr;
        if (root && !root->isElement()) root = nullptr;
        struct Sides { double l = 0, t = 0, r = 0, b = 0; };
        const auto sides = [](const ElementRect& r) { return Sides{r.x, r.y, static_cast<double>(r.x) + r.w, static_cast<double>(r.y) + r.h}; };
        Sides view, seen;
        double ratio = -1;
        std::optional<ElementRect> at = n && n->isElement() ? asLaidOut(n) : std::nullopt;
        const auto [sx, sy] = n ? self->scrolledAt(n) : ScrolledTo{};
        if (root) {
            if (const auto r = asLaidOut(root)) view = sides(*r);
            else at.reset();
            if (at && !isOrHolds(root, n)) at.reset();   // (never seen in what it isn't in)
        } else {
            view = {sx, sy, sx + self->host.viewport_w, sy + self->host.viewport_h};
        }
        const double w = view.r - view.l, h = view.b - view.t;
        const auto margin = [&](size_t i, double of) {
            const double v = a.size() > 3 + i ? rt.toNumber(a[3 + i]) : 0;
            return a.size() > 7 + i && rt.toBoolean(a[7 + i]) ? v * of / 100 : v;
        };
        view = {view.l - margin(3, w), view.t - margin(0, h), view.r + margin(1, w), view.b + margin(2, h)};
        if (at) {
            const Sides box = sides(*at);
            seen = box;
            const auto cut = [&](const Sides& by) {
                seen = {std::max(seen.l, by.l), std::max(seen.t, by.t), std::min(seen.r, by.r), std::min(seen.b, by.b)};
            };
            cut(view);
            // (Touching counts: a mark of no size at the end of a list is how pages know it's reached.)
            if (seen.r >= seen.l && seen.b >= seen.t && self->host.clip_as_laid_out)
                if (const auto c = self->host.clip_as_laid_out(n, root)) cut(sides(*c));
            if (seen.r >= seen.l && seen.b >= seen.t) {
                const double area = (box.r - box.l) * (box.b - box.t);
                ratio = area > 0 ? std::clamp((seen.r - seen.l) * (seen.b - seen.t) / area, 0.0, 1.0) : 1;
            }
        }
        if (!rt.toBoolean(arg(a, 2))) return Value::number(ratio);
        if (ratio < 0) seen = {sx, sy, sx, sy};
        std::vector<Value> out{Value::number(ratio)};
        for (const Sides& s : {seen, view})
            for (const double v : {s.l - sx, s.t - sy, s.r - s.l, s.b - s.t}) out.push_back(Value::number(v));
        return Value::object(rt.newArray(std::move(out)));
    });
    // __xwebTextRects(text node): its boxes as [x, y, width, height], in the viewport.
    method(rt.global(), u"__xwebTextRects", 1, [self](Runtime& rt, const Value&, Args a) {
        std::vector<Value> out;
        const Value v = arg(a, 0);
        Node* n = v.isObject() ? self->node(v) : nullptr;
        if (n && n->type == NodeType::Text && self->host.text_rects) {
            const auto [sx, sy] = self->pageScrolled();
            for (const ElementRect& r : self->host.text_rects(n))
                out.push_back(Value::object(rt.newArray({Value::number(r.x - sx), Value::number(r.y - sy), Value::number(r.w), Value::number(r.h)})));
        }
        return Value::object(rt.newArray(std::move(out)));
    });
    // __xwebPageSelection(document): [anchor, offset, focus, offset, text], null when nothing's selected,
    // undefined when nobody knows. A place in a shadow tree is its host's, from outside.
    method(rt.global(), u"__xwebPageSelection", 1, [self](Runtime& rt, const Value&, Args a) {
        if (!self->host.page_selection) return Value::undefined();
        const Node* root = arg(a, 0).isObject() ? self->node(arg(a, 0)) : nullptr;
        const auto s = self->pageSelection(root ? root : self->doc.root());
        if (!s) return Value::null();
        const auto place = [&](const Node* n, size_t at) -> std::pair<Value, Value> {
            if (n->containingShadowRoot()) {
                while (const Node* r = n->containingShadowRoot()) n = r->shadow_host;
                size_t i = 0;
                for (const Node* c : n->parent->children) {
                    if (c == n) break;
                    ++i;
                }
                return {self->wrap(n->parent), Value::number(static_cast<double>(i))};
            }
            if (n->isHtml("br") && n->parent) {   // (a blank line's: before it)
                const auto& in = n->parent->children;
                return {self->wrap(n->parent), Value::number(static_cast<double>(std::ranges::find(in, n) - in.begin()))};
            }
            return {self->wrap(const_cast<Node*>(n)), Value::number(static_cast<double>(js::utf16(n->data.substr(0, at)).size()))};
        };
        const auto [from, from_at] = place(s->anchor, s->anchor_at);
        const auto [to, to_at] = place(s->focus, s->focus_at);
        return Value::object(rt.newArray({from, from_at, to, to_at, Value::string(js::utf16(s->text))}));
    });
    // __xwebSelectPage(document, text node, offset, text node, offset), or with none: nothing.
    method(rt.global(), u"__xwebSelectPage", 5, [self](Runtime& rt, const Value&, Args a) {
        if (!self->host.select_page) return Value::undefined();
        PageScript::Host::PageSelection s;
        const Node* root = arg(a, 0).isObject() ? self->node(arg(a, 0)) : nullptr;
        if (!root) return Value::undefined();
        const auto place = [&](size_t i, const Node*& n, size_t& at) {
            n = arg(a, i).isObject() ? self->node(arg(a, i)) : nullptr;
            if (!n || (n->type != NodeType::Text && !n->isHtml("br")) || rootOf(n) != root) return false;
            const std::u16string wide = js::utf16(n->data);
            size_t u = static_cast<size_t>(std::clamp(rt.toIntegerOrInfinity(arg(a, i + 1)), 0.0, static_cast<double>(wide.size())));
            if (u > 0 && u < wide.size() && wide[u] >= 0xDC00 && wide[u] < 0xE000) --u;   // (not inside a pair)
            at = js::utf8(wide.substr(0, u)).size();
            return true;
        };
        const bool some = place(1, s.anchor, s.anchor_at) && place(3, s.focus, s.focus_at);
        self->host.select_page(root, some ? &s : nullptr);
        return Value::undefined();
    });
    // __xwebCopy(text, html): to the clipboard; whether it may.
    method(rt.global(), u"__xwebCopy", 2, [self](Runtime& rt, const Value&, Args a) {
        const auto said = [&](size_t i) { return arg(a, i).isString() ? js::utf8(rt.toStringValue(arg(a, i))) : std::string{}; };
        return Value::boolean(self->host.copy_text && self->host.copy_text(said(0), said(1)));
    });
    method(p, u"getClientRects", 0, [self](Runtime& rt, const Value& t, Args) {
        // None for an element without a box (display:none, or in one): jQuery's :hidden.
        Node* el = self->thisElement(t);
        if (!self->hasBox(el)) return Value::object(rt.newArray({}));
        const Value r = rt.call(rt.get(t, u"getBoundingClientRect"), t, {});
        return Value::object(rt.newArray({r}));
    });
    accessor(p, u"offsetWidth", [layoutOf](Runtime&, const Value& t, Args) { return Value::number(std::round(layoutOf(t).w)); });
    accessor(p, u"offsetHeight", [layoutOf](Runtime&, const Value& t, Args) { return Value::number(std::round(layoutOf(t).h)); });
    // offsetParent: the nearest positioned ancestor (or table cell, for a static box), else
    // the body; none for the body, the root, a fixed box or one outside the page. Offsets
    // are from it, so summing them up the chain lands on the page position.
    const auto offsetParentOf = [self](Node* el) -> Node* {
        if (!el || !self->inDocument(el) || el == self->doc.body() || el->isHtml("html")) return nullptr;
        if (!self->hasBox(el)) return nullptr;   // no box: display:none
        const auto position = [self](const Node* n) -> std::string {
            if (self->host.computed_value) return self->host.computed_value(n, "position").value_or("static");
            if (!self->host.computed_style) return "static";
            const auto m = self->host.computed_style(n);
            if (!m) return "static";
            const auto it = m->find("position");
            return it == m->end() ? "static" : it->second;
        };
        const std::string own = position(el);
        if (own == "fixed") return nullptr;
        Node* a = el->parent;
        for (int hops = 0; a && hops < 10000; ++hops) {
            if (a->type == NodeType::Fragment && a->shadow_host) { a = a->shadow_host; continue; }
            if (!a->isElement()) break;
            if (a == self->doc.body() || a->isHtml("html")) return self->doc.body();
            if (position(a) != "static") return a;
            if (own == "static" && (a->isHtml("td") || a->isHtml("th") || a->isHtml("table"))) return a;
            a = a->parent;
        }
        return self->doc.body();
    };
    accessor(p, u"offsetParent", [self, offsetParentOf](Runtime&, const Value& t, Args) { return self->wrap(offsetParentOf(self->thisElement(t))); });
    accessor(p, u"offsetLeft", [self, layoutOf, offsetParentOf](Runtime&, const Value& t, Args) {
        const Node* parent = offsetParentOf(self->thisElement(t));
        const float base = parent && parent != self->doc.body() ? layoutOf(self->wrap(const_cast<Node*>(parent))).x : 0;
        return Value::number(std::round(layoutOf(t).x - base));
    });
    accessor(p, u"offsetTop", [self, layoutOf, offsetParentOf](Runtime&, const Value& t, Args) {
        const Node* parent = offsetParentOf(self->thisElement(t));
        const float base = parent && parent != self->doc.body() ? layoutOf(self->wrap(const_cast<Node*>(parent))).y : 0;
        return Value::number(std::round(layoutOf(t).y - base));
    });
    // The root element's are the viewport's (documentElement.clientHeight is how scripts
    // ask how much of the page shows: lazy loaders, sticky headers, infinite scroll).
    const auto isRoot = [self](const Value& t) {
        const Node* el = self->thisElement(t);
        return el && el->parent && el->parent->type == NodeType::Document;
    };
    accessor(p, u"clientWidth", [self, layoutOf, isRoot](Runtime&, const Value& t, Args) {
        return Value::number(isRoot(t) ? self->host.viewport_w : std::round(layoutOf(t).w));
    });
    accessor(p, u"clientHeight", [self, layoutOf, isRoot](Runtime&, const Value& t, Args) {
        return Value::number(isRoot(t) ? self->host.viewport_h : std::round(layoutOf(t).h));
    });
    // Its box, or as far as what's in it reaches past that: its descendants' boxes, but not
    // past one that clips its own (lotteon.com's menu: one line of links, nowrap, longer than
    // its box; the page shows its "more" button when scrollWidth says so).
    const auto scrollSize = [self, rectOf](const Value& t) {
        const ElementRect r = rectOf(t);
        float right = r.x + r.w, bottom = r.y + r.h;
        const Node* el = self->thisElement(t);
        if (const auto b = el && self->host.scrolled_box ? self->host.scrolled_box(el) : std::nullopt) return std::pair<float, float>{b->content_w, b->content_h};
        // The page's own: its boxes already reach as far as the page does (and scripts ask
        // for document.body.scrollHeight as it scrolls).
        if (!el || !self->host.rect || !el->parent || el->parent->type == NodeType::Document || el == self->doc.body())
            return std::pair<float, float>{self->host.reach && el && (el == self->doc.documentElement() || el == self->doc.body()) ? std::max(r.w, self->host.reach()) : r.w, r.h};
        const auto clips = [self](const Node* n) {
            if (!self->host.computed_style) return false;
            const auto style = self->host.computed_style(n);
            if (!style) return false;
            for (const char* name : {"overflow-x", "overflow-y", "overflow"})
                if (const auto it = style->find(name); it != style->end() && it->second != "visible") return true;
            return false;
        };
        std::vector<const Node*> todo(el->children.rbegin(), el->children.rend());
        for (int seen = 0; !todo.empty() && seen < 2000; ++seen) {
            const Node* n = todo.back();
            todo.pop_back();
            if (!n->isElement()) continue;
            const auto box = self->host.rect(n);
            if (!box || (box->w <= 0 && box->h <= 0)) continue;   // not shown
            right = std::max(right, box->x + box->w);
            bottom = std::max(bottom, box->y + box->h);
            if (!n->children.empty() && !clips(n)) todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
        return std::pair<float, float>{right - r.x, bottom - r.y};
    };
    accessor(p, u"scrollWidth", [scrollSize](Runtime&, const Value& t, Args) { return Value::number(std::round(scrollSize(t).first)); });
    accessor(p, u"scrollHeight", [scrollSize](Runtime&, const Value& t, Args) { return Value::number(std::round(scrollSize(t).second)); });
    // How far it's scrolled: the root element, as the page is; a box that scrolls by itself, as that is.
    // (The body too, unless it's a box of its own.)
    const auto isPages = [self, isRoot](const Value& t) {
        const Node* el = self->thisElement(t);
        if (el && self->frameHolding(el)) return false;   // (a blank frame's: a box, here)
        return isRoot(t) || (el && el == self->doc.body() && !(self->host.scrolled_box && self->host.scrolled_box(el)));
    };
    const auto scrolledTo = [self, isPages](const Value& t) {
        if (isPages(t)) {
            const auto [left, top] = self->pageScrolled();
            return std::pair<float, float>{left, top};
        }
        const Node* el = self->thisElement(t);
        const auto b = el && self->host.scrolled_box ? self->host.scrolled_box(el) : std::nullopt;
        return b ? std::pair<float, float>{b->left, b->top} : std::pair<float, float>{0, 0};
    };
    // (Sliding there, if `behavior` or else its style says so.)
    const auto slides = [self](const Node* el, const Value& options) {
        std::string how = options.isObject() ? js::utf8(self->rt.toStringValue(self->rt.get(options, u"behavior"))) : "";
        if (how != "smooth" && how != "instant" && self->host.computed_value) how = self->host.computed_value(el, "scroll-behavior").value_or("");
        return how == "smooth";
    };
    const auto scrollElement = [self, isPages, slides](const Value& t, double left, double top, const Value& options = Value::undefined()) {
        const auto sane = [](double v) { return std::isfinite(v) ? static_cast<float>(std::clamp(v, 0.0, 1e8)) : 0.0f; };
        if (isPages(t)) {
            if (self->host.scroll_to) self->host.scroll_to(sane(left), sane(top));
        } else if (const Node* el = self->thisElement(t); el && self->host.scroll_box) self->host.scroll_box(el, sane(left), sane(top), slides(el, options));
    };
    accessor(p, u"scrollTop", [scrolledTo](Runtime&, const Value& t, Args) { return Value::number(scrolledTo(t).second); },
             [scrolledTo, scrollElement](Runtime& rt, const Value& t, Args a) {
                 const double to = rt.toNumber(arg(a, 0));
                 scrollElement(t, scrolledTo(t).first, to);
                 return Value::undefined();
             });
    accessor(p, u"scrollLeft", [scrolledTo](Runtime&, const Value& t, Args) { return Value::number(scrolledTo(t).first); },
             [scrolledTo, scrollElement](Runtime& rt, const Value& t, Args a) {
                 const double to = rt.toNumber(arg(a, 0));
                 scrollElement(t, to, scrolledTo(t).second);
                 return Value::undefined();
             });
    // scrollTo(left, top), or ({ left, top }): what's not given stays.
    const auto scrollElementTo = [scrolledTo, scrollElement](bool by) {
        return [scrolledTo, scrollElement, by](Runtime& rt, const Value& t, Args a) {
            const auto [left, top] = scrolledTo(t);
            double x = by ? 0 : left, y = by ? 0 : top;
            if (arg(a, 0).isObject()) {
                if (const Value v = rt.get(arg(a, 0), u"left"); !v.isUndefined()) x = rt.toNumber(v);
                if (const Value v = rt.get(arg(a, 0), u"top"); !v.isUndefined()) y = rt.toNumber(v);
            } else if (!a.empty()) {
                x = rt.toNumber(arg(a, 0));
                y = rt.toNumber(arg(a, 1));
            }
            scrollElement(t, x + (by ? left : 0), y + (by ? top : 0), arg(a, 0));
            return Value::undefined();
        };
    };
    method(p, u"scrollTo", 2, scrollElementTo(false));
    method(p, u"scroll", 2, scrollElementTo(false));
    method(p, u"scrollBy", 2, scrollElementTo(true));
    method(p, u"scrollIntoView", 0, [self, rectOf, slides](Runtime& rt, const Value& t, Args a) {
        // Each box around it that scrolls, to it; then the page. (To its start, unless told
        // otherwise; across, no further than shows it.)
        const Value how = arg(a, 0);
        std::string down = how.isObject() ? js::utf8(rt.toStringValue(rt.get(how, u"block"))) : how.isBoolean() && !rt.toBoolean(how) ? "end" : "start";
        std::string across = how.isObject() ? js::utf8(rt.toStringValue(rt.get(how, u"inline"))) : "nearest";
        const auto by = [](const std::string& to, float at, float size, float from, float shown) {
            const float start = at - from, end = at + size - from - shown;
            if (to == "center") return (start + end) / 2;
            if (to == "end") return end;
            if (to != "nearest") return start;
            if ((start >= 0 && end <= 0) || (start <= 0 && end >= 0)) return 0.0f;   // (all of it seen, or nothing but it)
            return std::abs(start) < std::abs(end) ? start : end;
        };
        if (across != "start" && across != "center" && across != "end") across = "nearest";
        const Node* el = self->thisElement(t);
        ElementRect at = rectOf(t);
        for (const Node* n = el ? el->parent : nullptr; n && self->host.scrolled_box && self->host.scroll_box && self->host.rect; n = n->parent ? n->parent : n->shadow_host) {
            if (!n->isElement() || (n->isHtml("html") && !self->frameHolding(n))) continue;   // (the page's: below)
            auto b = self->host.scrolled_box(n);
            if (!b && n->isHtml("body")) continue;
            const auto in = self->host.rect(n);
            if (!in) continue;
            // (One that hides what it's no room for scrolls too, by scripts: if it's hidden there.)
            const bool out = at.x < in->x - 0.5f || at.x + at.w > in->x + in->w + 0.5f || at.y < in->y - 0.5f || at.y + at.h > in->y + in->h + 0.5f;
            if (!b && !(out && self->host.computed_value && self->host.computed_value(n, "overflow").value_or("visible").find("hidden") != std::string::npos)) continue;
            const float left = b ? b->left : 0, top = b ? b->top : 0;
            const float x = std::max(0.0f, left + by(across, at.x, at.w, in->x, in->w)), y = std::max(0.0f, top + by(down, at.y, at.h, in->y, in->h));
            const bool smooth = slides(n, how);
            self->host.scroll_box(n, x, y, smooth);
            if (!smooth) {
                at = rectOf(t);
            } else if ((b = self->host.scrolled_box(n))) {   // (where it will be)
                at.x -= std::min(x, std::max(0.0f, b->content_w - in->w)) - left;
                at.y -= std::min(y, std::max(0.0f, b->content_h - in->h)) - top;
            }
        }
        if (self->host.scroll_to) {
            const auto [left, top] = self->pageScrolled();
            const float x = self->host.scroll_x ? by(across, at.x, at.w, left, static_cast<float>(self->host.viewport_w)) : 0;
            const float y = by(down, at.y, at.h, top, static_cast<float>(self->host.viewport_h));
            if (x != 0 || y != 0) self->host.scroll_to(std::max(0.0f, left + x), std::max(0.0f, top + y));
        }
        return Value::undefined();
    });
    method(p, u"focus", 0, [self](Runtime&, const Value& t, Args) {
        if (self->host.focus) self->host.focus(self->thisElement(t));
        return Value::undefined();
    });
    method(p, u"blur", 0, [self](Runtime&, const Value& t, Args) {
        if (self->host.blur) self->host.blur(self->thisElement(t));
        return Value::undefined();
    });
    method(p, u"click", 0, [self](Runtime&, const Value& t, Args) {
        Node* n = self->thisElement(t);
        if (controlKind(n) != ControlKind::None && isDisabled(n)) return Value::undefined();   // (one that's off can't be)
        self->clickByScript(n, [&] { return self->fire(n, u"click", true, true); });
        return Value::undefined();
    });
    // Form controls, through the page's form state.
    accessor(p, u"value", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisElement(t);
        const ControlKind k = controlKind(n);
        if (n->isHtml("option")) return str(optionValue(n));
        if (k == ControlKind::Select) {
            const int i = self->host.forms ? self->host.forms->selected(n) : -1;
            const auto opts = optionsOf(n);
            return i >= 0 ? str(optionValue(opts[static_cast<size_t>(i)])) : str("");
        }
        if (k == ControlKind::None) return Value::undefined();
        if (k == ControlKind::Checkbox || k == ControlKind::Radio) return str(self->attr(n, "value").empty() ? "on" : self->attr(n, "value"));
        return str(self->host.forms ? self->host.forms->value(n) : self->attr(n, "value"));
    }, [self](Runtime& rt, const Value& t, Args a) {
        Node* n = self->thisElement(t);
        const std::string v = js::utf8(rt.toStringValue(arg(a, 0)));
        const ControlKind k = controlKind(n);
        if (k == ControlKind::Select && self->host.forms) {
            const auto opts = optionsOf(n);
            int pick = -1;
            for (size_t i = 0; i < opts.size(); ++i)
                if (optionValue(opts[i]) == v) { pick = static_cast<int>(i); break; }
            self->host.forms->select(n, pick);
        } else if (isTypedInto(k) && self->host.forms) {
            const std::string was = self->host.forms->value(n);
            self->host.forms->setValue(n, fieldValue(n, v));
            // (The caret goes to its end, but stays, and what's selected, when it's the same again.)
            if (const size_t end = self->host.forms->value(n).size(); self->host.forms->value(n) != was) self->host.forms->setSelection(n, {end, end}), self->selectionMoved(n);
        } else if ((k == ControlKind::Range || k == ControlKind::Color) && self->host.forms) {
            self->host.forms->setValue(n, fieldValue(n, v));   // (a slider, a colour: the attribute is what a reset goes back to)
        } else if (k == ControlKind::File) {
            // (Emptied, so that the same file can be chosen again; a page can't choose one.)
            if (!v.empty()) domError(rt, "InvalidStateError", "a file input's value can only be set to nothing");
            if (self->host.forms) self->host.forms->setFiles(n, {});
        } else {
            self->setAttr(n, "value", v);
        }
        if (self->inDocument(n)) self->dirty.attribute(n);   // (its look and what's in it)
        else self->changedOutside(n);
        return Value::undefined();
    });
    accessor(p, u"checked", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisElement(t);
        return Value::boolean(self->host.forms ? self->host.forms->checked(n) : n->attr("checked") != nullptr);
    }, [self](Runtime& rt, const Value& t, Args a) {
        if (self->host.forms) self->host.forms->setChecked(self->thisElement(t), rt.toBoolean(arg(a, 0)));
        if (self->inDocument(self->thisElement(t))) self->dirty.attribute(self->thisElement(t));
        else self->changedOutside(self->thisElement(t));
        return Value::undefined();
    });
    accessor(p, u"indeterminate", [self](Runtime&, const Value& t, Args) {
        return Value::boolean(self->thisElement(t)->mixed);
    }, [self](Runtime& rt, const Value& t, Args a) {
        Node* n = self->thisElement(t);
        const bool on = rt.toBoolean(arg(a, 0));
        if (n->mixed == on) return Value::undefined();
        n->mixed = on;
        if (self->inDocument(n)) self->dirty = true;   // (:indeterminate, and how the box is drawn)
        else self->changedOutside(n);
        return Value::undefined();
    });
    accessor(p, u"selectedIndex", [self](Runtime&, const Value& t, Args) {
        return Value::number(self->host.forms ? self->host.forms->selected(self->thisElement(t)) : -1);
    }, [self](Runtime& rt, const Value& t, Args a) {
        if (self->host.forms) self->host.forms->select(self->thisElement(t), static_cast<int>(rt.toIntegerOrInfinity(arg(a, 0))));
        if (self->inDocument(self->thisElement(t))) self->dirty.attribute(self->thisElement(t));
        else self->changedOutside(self->thisElement(t));
        return Value::undefined();
    });
    accessor(p, u"options", [self](Runtime&, const Value& t, Args) {
        std::vector<Node*> nodes;
        for (const Node* o : optionsOf(self->thisElement(t))) nodes.push_back(const_cast<Node*>(o));
        return self->list(nodes);
    });
    accessor(p, u"type", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisElement(t);
        if (n->isHtml("select")) return str(n->attr("multiple") ? "select-multiple" : "select-one");
        if (n->isHtml("textarea")) return str("textarea");
        const std::string v = lower(self->attr(n, "type"));
        if (n->isHtml("button")) return str(controlKind(n) == ControlKind::Submit ? "submit" : controlKind(n) == ControlKind::Reset ? "reset" : "button");
        if (n->isHtml("fieldset")) return str("fieldset");
        if (n->isHtml("output")) return str("output");
        if (n->isHtml("input")) {
            static const std::unordered_set<std::string> kTypes = {
                "hidden", "text", "search", "tel", "url", "email", "password", "date", "month", "week", "time", "datetime-local", "number",
                "range", "color", "checkbox", "radio", "file", "submit", "image", "reset", "button"};
            return str(kTypes.contains(v) ? v : "text");
        }
        return str(self->attr(n, "type"));
    }, [self](Runtime& rt, const Value& t, Args a) {
        self->setAttr(self->thisElement(t), "type", js::utf8(rt.toStringValue(arg(a, 0))));
        return Value::undefined();
    });
    accessor(p, u"form", [self](Runtime&, const Value& t, Args) { return self->wrap(formOwner(self->thisElement(t))); });
    accessor(p, u"elements", [self](Runtime&, const Value& t, Args) {
        Node* f = self->thisElement(t);
        std::vector<Node*> out;
        // (One not in the page yet has its own, too: filled in first, put there after.)
        const bool set = f->isHtml("fieldset");   // (its own are what's in it)
        Node* top = f;
        while (top->parent && !set) top = top->parent;
        std::vector<Node*> todo{top};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            const bool listed = (controlKind(n) != ControlKind::None && !(controlKind(n) == ControlKind::Image && n->isHtml("input"))) ||
                                n->isHtml("fieldset") || n->isHtml("output") || n->isHtml("object");
            if (listed && n != f && (set || formOwner(n) == f)) out.push_back(n);
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
        return self->list(out);
    });
    // For the prelude: what a script said by setCustomValidity (:invalid asks), and a path's
    // points, its curves as short lines: how many, then each x and y, a contour at a time.
    // An option's select, and it: whether it's chosen; with a third, choosing it or not.
    method(p, u"[[chosen]]", 2, [self](Runtime& rt, const Value& t, Args a) {
        Node* select = self->thisElement(t);
        const Node* option = self->thisElement(arg(a, 0));
        if (!self->host.forms) return Value::boolean(option->attr("selected") != nullptr);
        if (a.size() < 2) return Value::boolean(self->host.forms->chosen(select, option));
        self->host.forms->choose(select, option, rt.toBoolean(arg(a, 1)));
        if (self->inDocument(select)) self->dirty.attribute(select);
        else self->changedOutside(select);
        return Value::undefined();
    });
    method(p, u"[[refused]]", 1, [self](Runtime& rt, const Value& t, Args a) {
        const Node* n = self->thisElement(t);
        if (!self->host.forms) return Value::undefined();
        if (rt.toBoolean(arg(a, 0))) self->host.forms->refused.insert(n);
        else self->host.forms->refused.erase(n);
        self->dirty = true;
        return Value::undefined();
    });
    method(p, u"[[pathPoints]]", 1, [](Runtime& rt, const Value&, Args a) {
        constexpr float kFine = 8;   // (its curves cut finer than for drawing)
        std::vector<Value> out;
        for (const auto& [points, closed] : parsePathData(js::utf8(rt.toStringValue(arg(a, 0))), kFine)) {
            if (points.empty()) continue;
            const bool back = closed && (points.front().x != points.back().x || points.front().y != points.back().y);
            out.push_back(Value::number(static_cast<double>(points.size() + (back ? 1 : 0))));
            const auto put = [&out](const Point& p) {
                out.push_back(Value::number(p.x));
                out.push_back(Value::number(p.y));
            };
            for (const Point& p : points) put(p);
            if (back) put(points.front());
        }
        return Value::object(rt.newArray(std::move(out)));
    });
    method(p, u"submit", 0, [self](Runtime&, const Value& t, Args) {
        Node* f = self->thisElement(t);
        if (self->asking_entries == f) return Value::undefined();
        if (self->closesDialog(f, nullptr)) return Value::undefined();
        self->tellEntries(f, nullptr);
        if (self->host.submit) self->host.submit(f, nullptr);
        return Value::undefined();
    });
    method(p, u"requestSubmit", 0, [self](Runtime& rt, const Value& t, Args a) {
        Node* f = self->thisElement(t);
        Node* by = arg(a, 0).isObject() ? self->node(arg(a, 0)) : nullptr;
        if (by && !isSubmitButton(controlKind(by))) rt.throwError("TypeError", "Failed to execute 'requestSubmit' on 'HTMLFormElement': The specified element is not a submit button.");
        if (by && formOwner(by) != f)
            domError(rt, "NotFoundError", "Failed to execute 'requestSubmit' on 'HTMLFormElement': The specified element is not owned by this form element.");
        if (self->mayGo(f, by) && self->host.submit) self->host.submit(f, by);
        return Value::undefined();
    });
    method(p, u"reset", 0, [self](Runtime&, const Value& t, Args) {
        self->resetForm(self->thisElement(t));
        return Value::undefined();
    });
    // style and classList: objects that read and write the element's attributes.
    accessor(p, u"style", [self](Runtime& rt, const Value& t, Args) {
        Node* el = self->thisElement(t);
        if (const auto it = self->style_wrappers.find(el); it != self->style_wrappers.end()) return Value::object(it->second);
        Object* s = rt.allocate<Object>(self->proto_style);
        s->host = el;
        s->host_kind = kStyleWrapper;
        if (self->style_wrappers.size() < 200000) self->style_wrappers[el] = s;
        return Value::object(s);
    }, [self](Runtime& rt, const Value& t, Args a) {
        self->setAttr(self->thisElement(t), "style", js::utf8(rt.toStringValue(arg(a, 0))));
        return Value::undefined();
    });
    accessor(p, u"classList", [self](Runtime& rt, const Value& t, Args) {
        Node* el = self->thisElement(t);
        Object* c = nullptr;
        if (const auto it = self->classlist_wrappers.find(el); it != self->classlist_wrappers.end()) {
            c = it->second;
        } else {
            c = rt.allocate<Object>(self->proto_classlist);
            c->host = el;
            c->host_kind = kClassListWrapper;
            if (self->classlist_wrappers.size() < 200000) self->classlist_wrappers[el] = c;
        }
        self->showTokens(c);
        return Value::object(c);
    }, [self](Runtime& rt, const Value& t, Args a) {
        self->setAttr(self->thisElement(t), "class", js::utf8(rt.toStringValue(arg(a, 0))));
        return Value::undefined();
    });
    accessor(p, u"isContentEditable", [self](Runtime&, const Value& t, Args) { return Value::boolean(isEditable(self->thisElement(t))); });
    accessor(p, u"tabIndex", [self](Runtime&, const Value& t, Args) {
        Node* el = self->thisElement(t);
        const std::string v = self->attr(el, "tabindex");
        if (!v.empty()) return Value::number(std::atoi(v.c_str()));
        // Controls and links are in the tab order without asking.
        const bool focusable = el->isHtml("button") || el->isHtml("input") || el->isHtml("select") || el->isHtml("textarea") ||
                               el->isHtml("iframe") || el->isHtml("summary") || ((el->isHtml("a") || el->isHtml("area")) && el->attr("href"));
        return Value::number(focusable ? 0 : -1);
    }, [self](Runtime& rt, const Value& t, Args a) {
        const double n = rt.toNumber(arg(a, 0));
        self->setAttr(self->thisElement(t), "tabindex", std::to_string(std::isfinite(n) ? static_cast<long long>(n) : 0));
        return Value::undefined();
    });

    // CSSStyleDeclaration.
    Object* st = proto_style;
    const auto styleNode = [self](const Value& t) -> Node* {
        if (!t.isObject() || t.asObject()->host_kind != kStyleWrapper) self->rt.throwError("TypeError", "not a style");
        return static_cast<Node*>(t.asObject()->host);
    };
    const auto getProp = [self, styleNode](const Value& t, const std::string& name) {
        auto decls = parseStyle(self->attr(styleNode(t), "style"));
        for (auto& d : decls) (void)takePriority(d.second);
        return givenValue(name, inlineValue(decls, name));
    };
    const auto setProp = [self, styleNode](const Value& t, const std::string& name, const std::string& value, bool important = false) {
        Node* n = styleNode(t);
        if (!scriptMaySet(name, value, self->doc.quirks)) return;   // (what's there stays)
        auto decls = parseStyle(self->attr(n, "style"));
        setInlineValue(decls, name, important && !value.empty() ? value + " !important" : value);
        self->setAttr(n, "style", serializeStyle(decls));
    };
    for (const char* prop : kStyleProperties) {
        const std::string css = cssName(prop);
        const auto get = [getProp, css](Runtime&, const Value& t, Args) { return str(getProp(t, css)); };
        const auto set = [setProp, css](Runtime& rt, const Value& t, Args a) {
            const Value v = arg(a, 0);
            std::string text = v.isNullish() ? "" : js::utf8(rt.toStringValue(v));
            // A bare number for a length: browsers ignore it; so do we, except 0.
            setProp(t, css, text);
            return Value::undefined();
        };
        accessor(st, js::utf16(prop).c_str(), get, set);
        // And by its CSS name, as style["background-image"] (Swiper's lazy loader set its
        // slides' pictures so: nexon.com's banner stayed its dark placeholder colour).
        if (css != prop) accessor(st, js::utf16(css).c_str(), get, set);
    }
    const auto propName = [](std::string name) { return name.starts_with("--") ? name : lower(name); };
    method(st, u"getPropertyValue", 1, [getProp, propName](Runtime& rt, const Value& t, Args a) { return str(getProp(t, propName(js::utf8(rt.toStringValue(arg(a, 0)))))); });
    method(st, u"setProperty", 2, [setProp](Runtime& rt, const Value& t, Args a) {
        const std::string name = js::utf8(rt.toStringValue(arg(a, 0)));
        const std::string priority = arg(a, 2).isNullish() ? "" : lower(js::utf8(rt.toStringValue(arg(a, 2))));
        if (!priority.empty() && priority != "important") return Value::undefined();   // (as browsers: nothing is set)
        setProp(t, name.starts_with("--") ? name : lower(name), arg(a, 1).isNullish() ? "" : js::utf8(rt.toStringValue(arg(a, 1))), !priority.empty());
        return Value::undefined();
    });
    method(st, u"getPropertyPriority", 1, [self, styleNode, propName](Runtime& rt, const Value& t, Args a) {
        const std::string name = propName(js::utf8(rt.toStringValue(arg(a, 0))));
        auto decls = parseStyle(self->attr(styleNode(t), "style"));
        for (auto d = decls.rbegin(); d != decls.rend(); ++d)
            if (d->first == name || styleCovers(d->first, name)) return str(takePriority(d->second) ? "important" : "");
        return str("");
    });
    accessor(st, u"length", [self, styleNode](Runtime&, const Value& t, Args) {
        return Value::number(static_cast<double>(parseStyle(self->attr(styleNode(t), "style")).size()));
    });
    method(st, u"item", 1, [self, styleNode](Runtime& rt, const Value& t, Args a) {
        const auto decls = parseStyle(self->attr(styleNode(t), "style"));
        const double i = rt.toIntegerOrInfinity(arg(a, 0));
        return str(i >= 0 && i < static_cast<double>(decls.size()) ? decls[static_cast<size_t>(i)].first : std::string{});
    });
    method(st, u"removeProperty", 1, [getProp, setProp, propName](Runtime& rt, const Value& t, Args a) {
        const std::string name = propName(js::utf8(rt.toStringValue(arg(a, 0))));
        const std::string old = getProp(t, name);
        setProp(t, name, "");
        return str(old);
    });
    accessor(st, u"cssText", [self, styleNode](Runtime&, const Value& t, Args) {
                 // As browsers give it: each declaration once, "name: value;".
                 auto decls = parseStyle(self->attr(styleNode(t), "style"));
                 for (auto& d : decls) d.second = givenValue(d.first, d.second);
                 return str(serializeStyle(decls));
             },
             [self, styleNode](Runtime& rt, const Value& t, Args a) {
                 self->setAttr(styleNode(t), "style", js::utf8(rt.toStringValue(arg(a, 0))));
                 return Value::undefined();
             });

    // DOMTokenList: classList, and relList, sandbox and such (the prelude's, by __xwebTokens).
    Object* cl = proto_classlist;
    const auto listOf = [self](const Value& t) -> Object* {
        if (!t.isObject() || t.asObject()->host_kind != kClassListWrapper) self->rt.throwError("TypeError", "not a token list");
        return t.asObject();
    };
    const auto store = [self](Object* list, const std::vector<std::string>& tokens) {
        std::string s;
        for (const auto& c : tokens) s += (s.empty() ? "" : " ") + c;
        self->setAttr(static_cast<Node*>(list->host), self->tokensAttr(list).c_str(), s);
        self->showTokens(list);
    };
    method(cl, u"add", 1, [self, listOf, store](Runtime& rt, const Value& t, Args a) {
        Object* o = listOf(t);
        auto list = self->tokensOf(o);
        for (const Value& v : a) {
            const std::string c = js::utf8(rt.toStringValue(v));
            if (c.empty()) domError(rt, "SyntaxError", "a class has a name");
            if (c.find_first_of(" \t\n\r\f") != std::string::npos) domError(rt, "InvalidCharacterError", "a class's name has no spaces");
            if (std::find(list.begin(), list.end(), c) == list.end()) list.push_back(c);
        }
        store(o, list);
        return Value::undefined();
    });
    method(cl, u"remove", 1, [self, listOf, store](Runtime& rt, const Value& t, Args a) {
        Object* o = listOf(t);
        auto list = self->tokensOf(o);
        for (const Value& v : a) std::erase(list, js::utf8(rt.toStringValue(v)));
        store(o, list);
        return Value::undefined();
    });
    method(cl, u"toggle", 1, [self, listOf, store](Runtime& rt, const Value& t, Args a) {
        Object* o = listOf(t);
        auto list = self->tokensOf(o);
        const std::string c = js::utf8(rt.toStringValue(arg(a, 0)));
        const bool has = std::find(list.begin(), list.end(), c) != list.end();
        const bool want = a.size() > 1 && !a[1].isUndefined() ? rt.toBoolean(a[1]) : !has;
        if (want && !has) list.push_back(c);
        if (!want && has) std::erase(list, c);
        store(o, list);
        return Value::boolean(want);
    });
    method(cl, u"contains", 1, [self, listOf](Runtime& rt, const Value& t, Args a) {
        const auto list = self->tokensOf(listOf(t));
        return Value::boolean(std::find(list.begin(), list.end(), js::utf8(rt.toStringValue(arg(a, 0)))) != list.end());
    });
    method(cl, u"replace", 2, [self, listOf, store](Runtime& rt, const Value& t, Args a) {
        Object* o = listOf(t);
        auto list = self->tokensOf(o);
        const std::string to = js::utf8(rt.toStringValue(arg(a, 1)));
        const auto it = std::find(list.begin(), list.end(), js::utf8(rt.toStringValue(arg(a, 0))));
        if (it == list.end()) return Value::boolean(false);
        // (The new one once, where the first of the two was.)
        const auto other = std::find(list.begin(), list.end(), to);
        if (other != list.end() && other != it) {
            *std::min(it, other) = to;
            list.erase(std::max(it, other));
        } else {
            *it = to;
        }
        store(o, list);
        return Value::boolean(true);
    });
    method(cl, u"item", 1, [self, listOf](Runtime& rt, const Value& t, Args a) {
        const auto list = self->tokensOf(listOf(t));
        const double i = rt.toIntegerOrInfinity(arg(a, 0));
        return i >= 0 && i < static_cast<double>(list.size()) ? str(list[static_cast<size_t>(i)]) : Value::null();
    });
    method(cl, u"supports", 1, [self, listOf](Runtime& rt, const Value& t, Args) {
        if (self->tokensAttr(listOf(t)) == "class") rt.throwError("TypeError", "class has no set of supported tokens");
        return Value::boolean(true);
    });
    const auto whole = [self, listOf](Runtime&, const Value& t, Args) {
        Object* o = listOf(t);
        return str(self->attr(static_cast<Node*>(o->host), self->tokensAttr(o).c_str()));
    };
    accessor(cl, u"length", [self, listOf](Runtime&, const Value& t, Args) { return Value::number(static_cast<double>(self->tokensOf(listOf(t)).size())); });
    accessor(cl, u"value", whole, [self, listOf](Runtime& rt, const Value& t, Args a) {
        Object* o = listOf(t);
        self->setAttr(static_cast<Node*>(o->host), self->tokensAttr(o).c_str(), js::utf8(rt.toStringValue(arg(a, 0))));
        self->showTokens(o);
        return Value::undefined();
    });
    method(cl, u"toString", 0, whole);
}

// ── Document ──────────────────────────────────────────────────────────────────

// A DOMTokenList's attribute: class, unless it was made for another (rel, sandbox: the
// name's kept on it where no script sees it).
static const PropertyKey& tokensAttrKey() {
    static const PropertyKey key(std::u16string(1, js::kPrivateMark) + u"#attribute" + js::kPrivateMark);
    return key;
}
std::string PageScript::Impl::tokensAttr(const Object* list) {
    const js::Property* p = list->own(tokensAttrKey());
    return p ? js::utf8(p->value.asString()) : "class";
}
std::vector<std::string> PageScript::Impl::tokensOf(const Object* list) {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    std::istringstream words(attr(static_cast<Node*>(list->host), tokensAttr(list).c_str()));
    for (std::string word; words >> word;)
        if (seen.insert(word).second) out.push_back(word);
    return out;
}
// Its tokens by index, as they are now (put again when it's asked for, or changed by it).
void PageScript::Impl::showTokens(Object* list) {
    const std::vector<std::string> tokens = tokensOf(list);
    const size_t n = std::min<size_t>(tokens.size(), 10000);
    const auto at = [](size_t i) { return PropertyKey(js::utf16(std::to_string(i))); };
    js::Property had;
    for (size_t i = n; rt.getOwnProperty(list, at(i), had); ++i) rt.deleteProperty(list, at(i));
    for (size_t i = 0; i < n; ++i) rt.put(list, at(i), str(tokens[i]), js::kEnumerable | js::kConfigurable);
}

void PageScript::Impl::installDocument() {
    Impl* self = this;
    Object* p = proto_document;
    // Each answers for the document it's asked of: the page's, or one a script made
    // (document.implementation.createHTMLDocument).
    accessor(p, u"documentElement", [self](Runtime&, const Value& t, Args) { return self->wrap(documentElementOf(self->docNode(t))); });
    accessor(p, u"head", [self](Runtime&, const Value& t, Args) { return self->wrap(childElementNamed(documentElementOf(self->docNode(t)), "head")); });
    accessor(p, u"body", [self](Runtime&, const Value& t, Args) { return self->wrap(childElementNamed(documentElementOf(self->docNode(t)), "body")); });
    accessor(p, u"title", [self](Runtime&, const Value& self_doc, Args) {
        std::vector<Node*> todo{self->docNode(self_doc)};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (n->isHtml("title")) {
                std::string t = n->textContent();
                // Whitespace collapsed, as the title is shown.
                std::string out;
                bool sp = false;
                for (char c : t) {
                    if (std::isspace(static_cast<unsigned char>(c))) { sp = !out.empty(); continue; }
                    if (sp) out += ' ';
                    sp = false;
                    out += c;
                }
                return str(out);
            }
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
        return str("");
    }, [self](Runtime& rt, const Value& self_doc, Args a) {
        const std::string text = js::utf8(rt.toStringValue(arg(a, 0)));
        std::vector<Node*> todo{self->docNode(self_doc)};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (n->isHtml("title")) {
                self->setText(n, text);
                return Value::undefined();
            }
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
        if (Node* head = childElementNamed(documentElementOf(self->docNode(self_doc)), "head")) {
            Node* t = self->doc.make(NodeType::Element);
            t->name = "title";
            head->append(t);
            self->setText(t, text);
        }
        return Value::undefined();
    });
    // document.implementation: documents of a script's own, apart from the page (jQuery
    // parses HTML in one). Nothing in them is shown or run.
    {
        Object* impl = rt.newObject();
        // DOMParser's work: a whole document from text, apart from the page (its scripts
        // don't run). XML types as XML, in their namespaces (OpenLayers reads its map's
        // WMTS capabilities so); one that isn't well-formed is a <parsererror>, as browsers
        // give.
        rt.method(impl, u"__parseDocument", 2, [self](Runtime& r, const Value&, Args a) {
            const std::string text = js::utf8(r.toStringValue(arg(a, 0)));
            if (text.size() > (32u << 20)) r.throwError("RangeError", "too much text to parse");
            const std::string type = arg(a, 1).isString() ? js::utf8(r.toStringValue(arg(a, 1))) : std::string("text/html");
            if (type != "text/html") {
                std::unique_ptr<Document> xml = parseXml(text);
                if (!xml) {
                    xml = std::make_unique<Document>();
                    Node* e = xml->make(NodeType::Element);
                    e->ns = Namespace::Other;
                    e->name = "parsererror";
                    auto x = std::make_shared<XmlName>();
                    x->uri = "http://www.mozilla.org/newlayout/xml/parsererror.xml";
                    x->local = "parsererror";
                    e->makeRare().xml = std::move(x);
                    Node* msg = xml->make(NodeType::Text);
                    msg->data = "XML Parsing Error: not well-formed";
                    e->append(msg);
                    xml->root()->append(e);
                }
                Node* d = self->doc.make(NodeType::Document);
                for (const Node* c : xml->root()->children) d->append(self->clone(c, true));
                return self->wrap(d);
            }
            const auto parsed = parseHtml(text);
            Node* d = self->doc.make(NodeType::Document);
            for (const Node* c : parsed->root()->children) d->append(self->clone(c, true));
            return self->wrap(d);
        });
        rt.method(impl, u"createHTMLDocument", 0, [self](Runtime& r, const Value&, Args a) {
            Node* d = self->doc.make(NodeType::Document);
            const auto element = [&](const char* tag, Node* parent) {
                Node* e = self->doc.make(NodeType::Element);
                e->ns = Namespace::Html;
                e->name = tag;
                parent->append(e);
                return e;
            };
            Node* dt = self->doc.make(NodeType::Doctype);
            dt->name = "html";
            d->append(dt);
            Node* html = element("html", d);
            Node* head = element("head", html);
            if (!arg(a, 0).isUndefined()) {
                Node* title = element("title", head);
                Node* text = self->doc.make(NodeType::Text);
                text->data = js::utf8(r.toStringValue(arg(a, 0)));
                title->append(text);
            }
            element("body", html);
            return self->wrap(d);
        });
        rt.method(impl, u"createDocument", 0, [self](Runtime&, const Value&, Args) {
            return self->wrap(self->doc.make(NodeType::Document));
        });
        rt.method(impl, u"hasFeature", 0, [](Runtime&, const Value&, Args) { return Value::boolean(true); });
        rt.put(p, u"implementation", Value::object(impl), js::kConfigurable);
    }
    // At a point of the window: the page's hit test, offset by how far it's scrolled.
    const auto at_point = [self](Runtime& rt, Args a) -> Node* {
        if (!self->host.element_at) return nullptr;
        const double x = rt.toNumber(arg(a, 0)), y = rt.toNumber(arg(a, 1));
        if (!std::isfinite(x) || !std::isfinite(y) || x < 0 || y < 0) return nullptr;
        if (x > self->host.viewport_w || y > self->host.viewport_h) return nullptr;
        const auto [sx, sy] = self->pageScrolled();
        return self->host.element_at(static_cast<float>(x) + sx, static_cast<float>(y) + sy);
    };
    method(p, u"elementFromPoint", 2, [self, at_point](Runtime& rt, const Value&, Args a) { return self->wrap(at_point(rt, a)); });
    method(p, u"elementsFromPoint", 2, [self, at_point](Runtime& rt, const Value&, Args a) {
        std::vector<Node*> out;
        for (Node* n = at_point(rt, a); n; n = n->parent)
            if (n->isElement()) out.push_back(n);
        return self->list(out);
    });
    method(p, u"getElementById", 1, [self](Runtime& rt, const Value& self_doc, Args a) {
        const std::string id = js::utf8(rt.toStringValue(arg(a, 0)));
        Node* const root = self->docNode(self_doc);
        // Where it was found last, if that's still so (the cache is let go whenever an
        // element with an id comes in or is given one); or that there was none, if nothing's
        // changed since.
        const bool cached = root == self->doc.root();
        if (cached && !self->everNamed(id)) return Value::null();
        if (cached) {
            if (const auto it = self->ids_found.find(id); it != self->ids_found.end()) {
                Node* n = it->second;
                const std::string* v = n->attr("id");
                const Node* top = n;
                while (top->parent) top = top->parent;
                if (v && *v == id && top == root) return self->wrap(n);
                self->ids_found.erase(it);
            }
            if (self->ids_absent_at != self->dom_version) {
                self->ids_absent_at = self->dom_version;
                self->ids_absent.clear();
            } else if (self->ids_absent.count(id)) {
                return Value::null();
            }
        }
        std::vector<Node*> todo{root};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (n->isElement())
                if (const std::string* v = n->attr("id"); v && *v == id) {
                    if (cached && self->ids_found.size() < 10000) self->ids_found[id] = n;
                    return self->wrap(n);
                }
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
        if (cached && self->ids_absent.size() < 10000) self->ids_absent.insert(id);
        return Value::null();
    });
    rt.method(rt.global(), u"__xwebEverNamed", 1, [self](Runtime& rt, const Value&, Args a) {
        return Value::boolean(self->everNamed(js::utf8(rt.toStringValue(arg(a, 0)))));
    });
    method(p, u"getElementsByName", 1, [self](Runtime& rt, const Value& self_doc, Args a) {
        const std::string want = js::utf8(rt.toStringValue(arg(a, 0)));
        std::vector<Node*> out;
        std::vector<Node*> todo{self->docNode(self_doc)};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (n->isElement())
                if (const std::string* v = n->attr("name"); v && *v == want) out.push_back(n);
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
        return self->list(out);
    });
    method(p, u"createElement", 1, [self](Runtime& rt, const Value&, Args a) {
        const std::string tag = lower(js::utf8(rt.toStringValue(arg(a, 0))));
        if (tag.empty() || tag.find_first_of(" <>/\"'=") != std::string::npos) rt.throwError("Error", "InvalidCharacterError: invalid tag name");
        // A defined custom element is made by its class, at once; `is` asks for a
        // customized built-in.
        std::string is;
        if (arg(a, 1).isObject()) {
            const Value v = rt.get(arg(a, 1), u"is");
            if (!v.isUndefined()) is = js::utf8(rt.toStringValue(v));
        }
        const auto def = self->custom_definitions.find(is.empty() ? tag : is);
        if (def != self->custom_definitions.end() && def->second.local_name == tag) {
            const Value made = rt.construct(Value::object(def->second.ctor), {});
            Node* n = self->node(made);
            if (!n || !n->isElement()) rt.throwError("TypeError", "the custom element's constructor didn't make an element");
            return made;
        }
        Node* n = self->doc.make(NodeType::Element);
        n->name = tag;
        if (!is.empty()) n->attrs.push_back({"is", is});
        return self->wrap(n);
    });
    method(p, u"createElementNS", 2, [self](Runtime& rt, const Value&, Args a) {
        const std::string ns = js::utf8(rt.toStringValue(arg(a, 0)));
        Node* n = self->doc.make(NodeType::Element);
        n->name = js::utf8(rt.toStringValue(arg(a, 1)));
        n->ns = ns == "http://www.w3.org/2000/svg" ? Namespace::Svg : ns == "http://www.w3.org/1998/Math/MathML" ? Namespace::MathMl : Namespace::Html;
        if (n->ns == Namespace::Html) n->name = lower(n->name);
        return self->wrap(n);
    });
    method(p, u"createTextNode", 1, [self](Runtime& rt, const Value&, Args a) {
        Node* n = self->doc.make(NodeType::Text);
        n->data = js::utf8(rt.toStringValue(arg(a, 0)));
        return self->wrap(n);
    });
    method(p, u"createComment", 1, [self](Runtime& rt, const Value&, Args a) {
        Node* n = self->doc.make(NodeType::Comment);
        n->data = js::utf8(rt.toStringValue(arg(a, 0)));
        return self->wrap(n);
    });
    method(p, u"createDocumentFragment", 0, [self](Runtime&, const Value&, Args) { return self->wrap(self->doc.make(NodeType::Fragment)); });
    method(p, u"createEvent", 1, [self](Runtime& rt, const Value&, Args a) {
        Object* e = self->makeEvent(u"", false, false);
        // By the interface's name, in any case, or an old name for it (MouseEvents).
        std::string want = lower(js::utf8(rt.toStringValue(arg(a, 0))));
        if (want.ends_with("events")) want.pop_back();
        for (const auto& [name, proto] : self->event_protos)
            if (lower(js::utf8(name)) == want) e->prototype = proto;
        return Value::object(e);
    });
    accessor(p, u"readyState", [self](Runtime&, const Value&, Args) { return str(self->ready_state); });
    accessor(p, u"URL", [self](Runtime&, const Value&, Args) { return str(self->host.url); });
    accessor(p, u"documentURI", [self](Runtime&, const Value&, Args) { return str(self->host.url); });
    accessor(p, u"baseURI", [self](Runtime&, const Value&, Args) { return str(self->host.base); });
    accessor(p, u"referrer", [self](Runtime&, const Value&, Args) { return str(self->host.referrer); });
    accessor(p, u"domain", [self](Runtime&, const Value&, Args) {
        const Url u = parseUrl(self->host.url);
        return str(u.authority.substr(0, u.authority.find(':')));
    });
    // document.cookie: the cookies the page's scripts set, for its origin and path.
    const auto cookieOrigin = [self] {
        const Url u = parseUrl(self->host.url);
        return u.scheme + "://" + u.authority;
    };
    const auto cookiePath = [self] {
        const Url u = parseUrl(self->host.url);
        return u.path.empty() ? std::string("/") : u.path;
    };
    const auto nowMs = [] {
        return std::chrono::duration<double, std::milli>(std::chrono::system_clock::now().time_since_epoch()).count();
    };
    accessor(p, u"cookie", [self, cookieOrigin, cookiePath, nowMs](Runtime&, const Value&, Args) {
        if (self->host.cookie) {
            // The browser's, read again after a while, a set or a response (Set-Cookie):
            // pages read it in loops.
            const double now = self->now();
            if (!self->net_cookie || now - self->net_cookie_at > 1000) {
                self->net_cookie = self->host.cookie(self->host.url, nullptr);
                self->net_cookie_at = now;
            }
            if (self->net_cookie) return str(*self->net_cookie);
        }
        auto& jar = Impl::cookieJar()[cookieOrigin()];
        const double now = nowMs();
        std::erase_if(jar, [now](const Impl::PageCookie& c) { return c.expires >= 0 && c.expires <= now; });
        const std::string path = cookiePath();
        std::vector<const Impl::PageCookie*> shown;
        for (const auto& c : jar) {
            const bool under = path.starts_with(c.path) && (c.path.size() == path.size() || c.path.ends_with('/') || path[c.path.size()] == '/');
            if (under) shown.push_back(&c);
        }
        std::stable_sort(shown.begin(), shown.end(), [](const auto* a, const auto* b) { return a->path.size() > b->path.size(); });
        std::string out;
        for (const auto* c : shown) {
            if (!out.empty()) out += "; ";
            out += c->name.empty() ? c->value : c->name + "=" + c->value;
        }
        return str(out);
    }, [self, cookieOrigin, cookiePath, nowMs](Runtime& rt, const Value&, Args a) {
        const std::string text = js::utf8(rt.toStringValue(arg(a, 0)));
        if (text.size() > 4096) return Value::undefined();
        if (self->host.cookie) {
            self->net_cookie.reset();
            if (self->host.cookie(self->host.url, &text)) return Value::undefined();
        }
        const auto trim = [](std::string v) {
            const size_t b = v.find_first_not_of(" \t"), e = v.find_last_not_of(" \t");
            return b == std::string::npos ? std::string{} : v.substr(b, e - b + 1);
        };
        std::vector<std::string> parts;
        size_t at = 0;
        while (at <= text.size()) {
            const size_t semi = text.find(';', at);
            parts.push_back(trim(text.substr(at, semi == std::string::npos ? std::string::npos : semi - at)));
            if (semi == std::string::npos) break;
            at = semi + 1;
        }
        if (parts.empty()) return Value::undefined();
        Impl::PageCookie c;
        const size_t eq = parts[0].find('=');
        c.name = trim(eq == std::string::npos ? std::string{} : parts[0].substr(0, eq));
        c.value = trim(eq == std::string::npos ? parts[0] : parts[0].substr(eq + 1));
        // Its directory by default, as browsers have it.
        std::string def = cookiePath();
        def = def.substr(0, std::max<size_t>(1, def.rfind('/')));
        c.path = def.empty() ? "/" : def;
        const std::string host = parseUrl(self->host.url).authority;
        for (size_t i = 1; i < parts.size(); ++i) {
            const size_t e2 = parts[i].find('=');
            const std::string k = lower(trim(parts[i].substr(0, e2)));
            const std::string v = e2 == std::string::npos ? std::string{} : trim(parts[i].substr(e2 + 1));
            if (k == "path" && v.starts_with("/")) c.path = v;
            else if (k == "max-age") {
                char* end = nullptr;
                const double secs = std::strtod(v.c_str(), &end);
                if (end != v.c_str()) c.expires = secs <= 0 ? 0 : nowMs() + secs * 1000;
            } else if (k == "expires" && c.expires < 0) {
                const Value parse = rt.get(rt.get(Value::object(rt.global()), u"Date"), u"parse");
                const Value arg_v = str(v);
                const Value when = rt.call(parse, Value::undefined(), std::span<const Value>(&arg_v, 1));
                if (when.isNumber() && std::isfinite(when.asNumber())) c.expires = std::max(0.0, when.asNumber());
            } else if (k == "domain") {
                // Only this site's: a host that ends with it (another site's is refused).
                std::string d = lower(v);
                if (d.starts_with('.')) d.erase(0, 1);
                const std::string h = lower(host.substr(0, host.find(':')));
                if (!(h == d || (h.size() > d.size() && h.ends_with("." + d)))) return Value::undefined();
            }
        }
        auto& jar = Impl::cookieJar()[cookieOrigin()];
        std::erase_if(jar, [&](const Impl::PageCookie& o) { return o.name == c.name && o.path == c.path; });
        const bool gone = c.expires == 0 || (c.expires > 0 && c.expires <= nowMs());
        if (!gone && jar.size() < 300) jar.push_back(std::move(c));
        return Value::undefined();
    });
    accessor(p, u"characterSet", [](Runtime&, const Value&, Args) { return str("UTF-8"); });
    accessor(p, u"charset", [](Runtime&, const Value&, Args) { return str("UTF-8"); });
    accessor(p, u"compatMode", [self](Runtime&, const Value&, Args) { return str(self->doc.quirks ? "BackCompat" : "CSS1Compat"); });
    accessor(p, u"contentType", [](Runtime&, const Value&, Args) { return str("text/html"); });
    accessor(p, u"visibilityState", [self](Runtime&, const Value&, Args) { return str(self->hidden ? "hidden" : "visible"); });
    accessor(p, u"hidden", [self](Runtime&, const Value&, Args) { return Value::boolean(self->hidden); });
    accessor(p, u"defaultView", [self](Runtime&, const Value& t, Args) {
        const Impl::FrameScope* f = self->frameHolding(self->docNode(t));
        return Value::object(f ? f->window : self->rt.global());
    });
    accessor(p, u"currentScript", [self](Runtime&, const Value&, Args) { return self->wrap(self->current_script); });
    accessor(p, u"activeElement", [self](Runtime&, const Value& t, Args) {
        // (One in a blank frame: its document's; the page's is the frame.)
        Node* d = self->docNode(t);
        const Node* focused = self->host.forms ? self->host.forms->focused : nullptr;
        for (int depth = 0; focused && depth < 16; ++depth) {
            const Node* top = focused;
            while (top->parent || top->shadow_host) top = top->parent ? top->parent : top->shadow_host;
            if (top == d) return self->wrap(focused);
            const Impl::FrameScope* f = self->frameHolding(top);
            focused = f ? f->iframe : nullptr;
        }
        return self->wrap(childElementNamed(documentElementOf(d), "body"));
    });
    method(p, u"hasFocus", 0, [](Runtime&, const Value&, Args) { return Value::boolean(true); });
    const auto collection = [self](std::function<bool(const Node*)> keep) {
        return [self, keep](Runtime&, const Value& t, Args) {
            std::vector<Node*> out;
            std::vector<Node*> todo{self->docNode(t)};
            while (!todo.empty()) {
                Node* n = todo.back();
                todo.pop_back();
                if (n->isElement() && keep(n)) out.push_back(n);
                todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
            }
            return self->list(out);
        };
    };
    accessor(p, u"forms", collection([](const Node* n) { return n->isHtml("form"); }));
    accessor(p, u"images", collection([](const Node* n) { return n->isHtml("img"); }));
    accessor(p, u"links", collection([](const Node* n) { return (n->isHtml("a") || n->isHtml("area")) && n->attr("href"); }));
    accessor(p, u"scripts", collection([](const Node* n) { return n->isHtml("script"); }));
    // document.write: what it writes goes at the end of the body.
    const auto write = [self](bool newline) {
        return [self, newline](Runtime& rt, const Value& t, Args a) {
            std::string html;
            for (const Value& v : a) html += js::utf8(rt.toStringValue(v));
            if (newline) html += "\n";
            // To a document a script made: that one's text (its scripts don't run), from its
            // first write on, or since it was opened.
            if (Node* d = self->docNode(t); d != self->doc.root()) {
                std::string& text = self->made_writes[d];
                if (text.size() + html.size() > (16u << 20)) return Value::undefined();
                text += html;
                while (!d->children.empty()) self->detach(d->children.back());
                const auto parsed = parseHtml(text);
                for (const Node* c : parsed->root()->children) d->append(self->clone(c, true));
                return Value::undefined();
            }
            // From a script the page didn't wait for, there's no place in it to write to.
            if (const Node* s = self->current_script; s && s->attr("src") && Impl::deferred(s)) return Value::undefined();
            // While a script runs, what it writes is one stream, parsed when it's done: a
            // tag may come in pieces (yes24's ad server writes '<script type=', then "'",
            // then 'text/javascript'...).
            if (self->current_script) {
                if (self->write_buffer.size() + html.size() > (16u << 20)) return Value::undefined();
                self->write_buffer += html;
                // While the page is read: in now, if it's whole.
                if (self->parsing && Impl::writtenWhole(self->write_buffer)) self->flushWrites(self->current_script, false);
                return Value::undefined();
            }
            self->insertWritten(html, nullptr);
            return Value::undefined();
        };
    };
    method(p, u"write", 1, write(false));
    method(p, u"writeln", 1, write(true));
    method(p, u"open", 0, [self](Runtime&, const Value& t, Args) {
        if (Node* d = self->docNode(t); d != self->doc.root()) {
            self->made_writes[d].clear();
            while (!d->children.empty()) self->detach(d->children.back());
        }
        return t;
    });
    method(p, u"close", 0, [self](Runtime&, const Value& t, Args) {
        self->made_writes.erase(self->docNode(t));
        return Value::undefined();
    });
}

// ── window ────────────────────────────────────────────────────────────────────

void PageScript::Impl::installWindow() {
    Impl* self = this;
    Object* g = rt.global();
    rt.put(g, u"window", Value::object(g));
    rt.put(g, u"self", Value::object(g));
    rt.put(g, u"top", Value::object(g));
    rt.put(g, u"parent", Value::object(g));
    rt.put(g, u"frames", Value::object(g));
    rt.put(g, u"opener", Value::null());       // (no window opened this one)
    rt.put(g, u"frameElement", Value::null()); // (nor is it in a frame)
    rt.put(g, u"document", wrap(doc.root()), host.worker ? js::kConfigurable : 0);   // (a worker's goes)
    rt.put(g, u"name", str(host.window_name));   // (a frame's: its <iframe>'s name, how SafeFrame hands an ad over)
    rt.put(g, u"closed", Value::boolean(false));
    rt.put(g, u"isSecureContext", Value::boolean([&] {
        const Url u = parseUrl(host.url);     // (this computer's own pages are too, as in browsers)
        const std::string at = u.authority.substr(0, u.authority.rfind(':'));
        return u.scheme == "https" || (u.scheme == "http" && (at == "localhost" || at == "127.0.0.1" || at == "[::1]" || at.ends_with(".localhost")));
    }()));
    rt.put(g, u"origin", str([&] {
        const Url u = parseUrl(host.url);
        return u.scheme + "://" + u.authority;
    }()));
    accessor(g, u"innerWidth", [self](Runtime&, const Value&, Args) { return Value::number(self->host.viewport_w); });
    accessor(g, u"innerHeight", [self](Runtime&, const Value&, Args) { return Value::number(self->host.viewport_h); });
    accessor(g, u"outerWidth", [self](Runtime&, const Value&, Args) { return Value::number(self->host.viewport_w); });
    accessor(g, u"outerHeight", [self](Runtime&, const Value&, Args) { return Value::number(self->host.viewport_h); });
    rt.put(g, u"devicePixelRatio", Value::number(1));
    const auto scrollY = [self](Runtime&, const Value&, Args) { return Value::number(self->pageScrolled().y); };
    const auto scrollX = [self](Runtime&, const Value&, Args) { return Value::number(self->pageScrolled().x); };
    accessor(g, u"scrollY", scrollY);
    accessor(g, u"pageYOffset", scrollY);
    accessor(g, u"scrollX", scrollX);
    accessor(g, u"pageXOffset", scrollX);
    const auto scrollTo = [self](bool by) {
        return [self, by](Runtime& rt, const Value&, Args a) {
            const auto [left, top] = self->pageScrolled();
            double x = by ? 0 : left, y = by ? 0 : top;   // (what's not given stays)
            if (arg(a, 0).isObject()) {
                if (const Value v = rt.get(arg(a, 0), u"left"); !v.isUndefined()) x = rt.toNumber(v);
                if (const Value v = rt.get(arg(a, 0), u"top"); !v.isUndefined()) y = rt.toNumber(v);
            } else {
                x = rt.toNumber(arg(a, 0));
                y = rt.toNumber(arg(a, 1));
            }
            if (std::isnan(x)) x = 0;
            if (std::isnan(y)) y = 0;
            if (by) x += left, y += top;
            if (self->host.scroll_to) self->host.scroll_to(static_cast<float>(x), static_cast<float>(y));
            return Value::undefined();
        };
    };
    method(g, u"scrollTo", 2, scrollTo(false));
    method(g, u"scroll", 2, scrollTo(false));
    method(g, u"scrollBy", 2, scrollTo(true));
    Object* screen = rt.newObject();
    accessor(screen, u"width", [self](Runtime&, const Value&, Args) { return Value::number(self->host.viewport_w); });
    accessor(screen, u"height", [self](Runtime&, const Value&, Args) { return Value::number(self->host.viewport_h); });
    rt.put(screen, u"colorDepth", Value::number(24));
    rt.put(g, u"screen", Value::object(screen));

    // location
    Object* loc = rt.newObject();
    location_object = loc;   // (rooted: nothing the collector sees holds it)
    const auto part = [self](std::function<std::string(const Url&)> f) {
        return [self, f](Runtime&, const Value&, Args) { return str(f(parseUrl(self->host.url))); };
    };
    accessor(loc, u"href", part([](const Url& u) { return u.toString(); }), [self](Runtime& rt, const Value&, Args a) {
        self->goTo(resolveUrl(self->host.base, js::utf8(rt.toStringValue(arg(a, 0)))), false);
        return Value::undefined();
    });
    accessor(loc, u"protocol", part([](const Url& u) { return u.scheme + ":"; }));
    accessor(loc, u"host", part([](const Url& u) { return u.authority; }));
    accessor(loc, u"hostname", part([](const Url& u) { return u.authority.substr(0, u.authority.find(':')); }));
    accessor(loc, u"port", part([](const Url& u) { const size_t c = u.authority.find(':'); return c == std::string::npos ? std::string{} : u.authority.substr(c + 1); }));
    accessor(loc, u"pathname", part([](const Url& u) { return u.path.empty() ? std::string("/") : u.path; }));
    accessor(loc, u"search", part([](const Url& u) { return u.has_query && !u.query.empty() ? "?" + u.query : std::string{}; }));
    accessor(loc, u"hash", part([](const Url& u) { return u.has_fragment && !u.fragment.empty() ? "#" + u.fragment : std::string{}; }), [self](Runtime& rt, const Value&, Args a) {
        std::string to = js::utf8(rt.toStringValue(arg(a, 0)));
        if (!to.starts_with("#")) to.insert(0, "#");
        if (to != "#" || parseUrl(self->host.url).has_fragment) self->goTo(resolveUrl(self->host.url, to), false);
        return Value::undefined();
    });
    // (A worker made of a blob: URL is at that URL, and has the origin it was made in.)
    accessor(loc, u"origin", part([](const Url& u) -> std::string {
        if (u.scheme != "blob") return u.scheme + "://" + u.authority;
        const Url inner = parseUrl(u.path);
        return inner.scheme == "http" || inner.scheme == "https" ? inner.scheme + "://" + inner.authority : "null";
    }));
    const auto go = [self](bool replace) {
        return [self, replace](Runtime& rt, const Value&, Args a) {
            self->goTo(resolveUrl(self->host.base, js::utf8(rt.toStringValue(arg(a, 0)))), replace);
            return Value::undefined();
        };
    };
    method(loc, u"assign", 1, go(false));
    method(loc, u"replace", 1, go(true));
    method(loc, u"reload", 0, [self](Runtime&, const Value&, Args) {
        if (self->host.travel) self->host.travel(0);
        else if (self->host.navigate) self->host.navigate(self->host.url);
        return Value::undefined();
    });
    method(loc, u"toString", 0, part([](const Url& u) { return u.toString(); }));
    {
        // ancestorOrigins: a DOMStringList (here an array with its item() and contains()).
        std::vector<Value> origins;
        for (const std::string& o : host.ancestor_origins) origins.push_back(str(o));
        Object* list = rt.newArray(std::move(origins));
        method(list, u"item", 1, [](Runtime& rt, const Value& t, Args a) {
            const Value v = rt.get(t, PropertyKey(rt.toStringValue(arg(a, 0))));
            return v.isUndefined() ? Value::null() : v;
        });
        method(list, u"contains", 1, [self](Runtime& rt, const Value&, Args a) {
            const std::string want = js::utf8(rt.toStringValue(arg(a, 0)));
            for (const std::string& o : self->host.ancestor_origins)
                if (o == want) return Value::boolean(true);
            return Value::boolean(false);
        });
        rt.put(loc, u"ancestorOrigins", Value::object(list));
    }
    accessor(g, u"location", [loc](Runtime&, const Value&, Args) { return Value::object(loc); }, [self](Runtime& rt, const Value&, Args a) {
        self->goTo(resolveUrl(self->host.base, js::utf8(rt.toStringValue(arg(a, 0)))), false);
        return Value::undefined();
    });
    // Only the page's own document has this location; one a script made (DOMParser,
    // createHTMLDocument) has none, so going somewhere through it can't move the page.
    accessor(proto_document, u"location", [self, loc](Runtime&, const Value& t, Args) {
        return self->node(t) == self->doc.root() ? Value::object(loc) : Value::null();
    }, [self](Runtime& rt, const Value& t, Args a) {
        if (self->node(t) == self->doc.root()) self->goTo(resolveUrl(self->host.base, js::utf8(rt.toStringValue(arg(a, 0)))), false);
        return Value::undefined();
    });

    // history: the address changes without loading (single-page sites), and back again.
    // Its state (slots[0]) is a copy of what was pushed, as browsers keep it: a page that
    // replaceState({key}) and reads history.state.key back (daangn.com's scroll restorer
    // threw, and its page's times never came).
    Object* history = rt.newObject();
    history->slots = {Value::null(), Value::null()};
    history_object = history;
    history_length = std::max(host.history_length, host.history_before + 1);
    history_urls = {host.url};
    const auto push = [self, history](bool add) {
        return [self, add, history](Runtime& rt, const Value&, Args a) {
            Value state = arg(a, 0);
            if (!state.isNullish()) {
                const Value clone = rt.get(Value::object(rt.global()), u"structuredClone");
                if (rt.isCallable(clone)) state = rt.call(clone, Value::undefined(), std::span<const Value>(&state, 1));
            } else {
                state = Value::null();
            }
            if (!arg(a, 2).isNullish()) {
                // Only within the page's own origin, as browsers allow it (a page can't take
                // on another site's address): a SecurityError, and nothing changes.
                const std::string to = resolveUrl(self->host.url, js::utf8(rt.toStringValue(arg(a, 2))));
                const Url from = parseUrl(self->host.url), next = parseUrl(to);
                const auto lower = [](std::string v) { for (char& c : v) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a'); return v; };
                if (next.scheme != from.scheme || lower(next.authority) != lower(from.authority))
                    rt.throwError("Error", "SecurityError: history." + std::string(add ? "pushState" : "replaceState") +
                                               " to another origin");
                self->host.url = to;
            }
            if (add) {
                self->addHistory(state);
            } else {
                history->slots[0] = history->slots[1 + self->history_at] = state;
                self->history_urls[self->history_at] = self->host.url;
            }
            if (self->host.address_changed) self->host.address_changed(self->host.url, add, self->history_at);
            return Value::undefined();
        };
    };
    method(history, u"pushState", 3, push(true));
    method(history, u"replaceState", 3, push(false));
    const auto travel = [self](double by) {
        const int n = std::isfinite(by) ? static_cast<int>(std::clamp(by, -10000.0, 10000.0)) : 0;
        if (self->host.travel) {
            self->host.travel(n);
        } else if (n != 0) {   // (a frame: within its own)
            self->laterTask([self, n] {
                const long to = static_cast<long>(self->history_at) + n;
                if (to >= 0 && to < static_cast<long>(self->history_urls.size())) (void)self->traversed(static_cast<size_t>(to));
            });
        }
        return Value::undefined();
    };
    method(history, u"back", 0, [travel](Runtime&, const Value&, Args) { return travel(-1); });
    method(history, u"forward", 0, [travel](Runtime&, const Value&, Args) { return travel(1); });
    method(history, u"go", 0, [travel](Runtime& rt, const Value&, Args a) { return travel(arg(a, 0).isUndefined() ? 0 : rt.toNumber(arg(a, 0))); });
    accessor(history, u"length", [self](Runtime&, const Value&, Args) { return Value::number(static_cast<double>(self->history_length)); });
    accessor(history, u"state", [history](Runtime&, const Value&, Args) { return history->slots.empty() ? Value::null() : history->slots[0]; });
    rt.put(g, u"history", Value::object(history));

    // navigator
    Object* nav = rt.newObject();
    // Configurable, as their accessors are a browser's: a page may define its own over them
    // (tving.com's app redefines onLine, and stopped where it couldn't).
    rt.put(nav, u"userAgent", str(shared::kWebUserAgent), js::kEnumerable | js::kConfigurable);
    rt.put(nav, u"appName", str("Netscape"), js::kEnumerable | js::kConfigurable);
    rt.put(nav, u"appVersion", str(shared::kWebUserAgent + 8), js::kEnumerable | js::kConfigurable);   // (without its "Mozilla/")
    rt.put(nav, u"platform", str("FreeBSD amd64"), js::kEnumerable | js::kConfigurable);
    rt.put(nav, u"vendor", str(""), js::kEnumerable | js::kConfigurable);
    const shared::WebLanguage& reads = shared::webLanguageAt(g_language.load());
    rt.put(nav, u"language", str(reads.first), js::kEnumerable | js::kConfigurable);
    Object* languages = rt.newArray(reads.third ? std::vector<Value>{str(reads.first), str(reads.second), str(reads.third)}
                                                : std::vector<Value>{str(reads.first), str(reads.second)});
    rt.put(nav, u"languages", Value::object(languages), js::kEnumerable | js::kConfigurable);
    rt.put(nav, u"onLine", Value::boolean(true), js::kEnumerable | js::kConfigurable);
    rt.put(nav, u"cookieEnabled", Value::boolean(true), js::kEnumerable | js::kConfigurable);
    rt.put(nav, u"hardwareConcurrency", Value::number(4), js::kEnumerable | js::kConfigurable);
    rt.put(nav, u"maxTouchPoints", Value::number(0), js::kEnumerable | js::kConfigurable);
    rt.put(nav, u"webdriver", Value::boolean(false), js::kEnumerable | js::kConfigurable);
    rt.put(g, u"navigator", Value::object(nav));

    // Timers.
    const auto addTimer = [self](bool repeat) {
        return [self, repeat](Runtime& rt, const Value&, Args a) {
            Value fn = arg(a, 0);
            if (!rt.isCallable(fn)) {
                // A string of code.
                const Runtime::Result r = rt.evaluate("(function () {\n" + js::utf8(rt.toStringValue(fn)) + "\n})", "timer");
                if (!r.ok) return Value::number(0);
                fn = r.value;
            }
            if (self->timers.size() >= kMaxTimers) rt.throwError("RangeError", "too many timers");
            double delay = rt.toNumber(arg(a, 1));
            if (std::isnan(delay) || delay < 0) delay = 0;
            if (!repeat && self->timer_level >= 5) delay = std::max(delay, 4.0);
            Timer t{self->next_timer++, self->now() + delay, std::max(delay, 4.0), repeat, fn, {}, self->timer_level + 1};
            if (a.size() > 2) t.args.assign(a.begin() + 2, a.end());
            self->timers.push_back(std::move(t));
            return Value::number(self->timers.back().id);
        };
    };
    method(g, u"__xwebTask", 1, [self](Runtime& rt, const Value&, Args a) {
        if (!rt.isCallable(arg(a, 0))) rt.throwError("TypeError", "not a function");
        if (self->tasks.size() >= kMaxTimers) rt.throwError("RangeError", "too many tasks");
        self->tasks.push_back({arg(a, 0), self->now()});
        return Value::undefined();
    });
    method(g, u"setTimeout", 2, addTimer(false));
    method(g, u"setInterval", 2, addTimer(true));
    const auto clearTimer = [self](Runtime& rt, const Value&, Args a) {
        const int id = static_cast<int>(rt.toIntegerOrInfinity(arg(a, 0)));
        std::erase_if(self->timers, [id](const Timer& t) { return t.id == id; });
        return Value::undefined();
    };
    method(g, u"clearTimeout", 1, clearTimer);
    method(g, u"clearInterval", 1, clearTimer);
    method(g, u"requestAnimationFrame", 1, [self](Runtime& rt, const Value&, Args a) {
        if (!rt.isCallable(arg(a, 0))) rt.throwError("TypeError", "requestAnimationFrame needs a function");
        if (self->frames.size() >= kMaxTimers) rt.throwError("RangeError", "too many frames requested");
        self->frames.emplace_back(self->next_timer++, arg(a, 0));
        return Value::number(self->frames.back().first);
    });
    method(g, u"cancelAnimationFrame", 1, [self](Runtime& rt, const Value&, Args a) {
        const int id = static_cast<int>(rt.toIntegerOrInfinity(arg(a, 0)));
        std::erase_if(self->frames, [id](const auto& f) { return f.first == id; });
        // One still waiting in the round that's running now is skipped too.
        for (auto& [fid, fn] : self->running_frames)
            if (fid == id) fn = Value::undefined();
        return Value::undefined();
    });
    method(g, u"__xwebIdle", 2, [self](Runtime& rt, const Value&, Args a) {
        if (!rt.isCallable(arg(a, 0))) rt.throwError("TypeError", "not a function");
        if (self->idles.size() >= kMaxTimers) rt.throwError("RangeError", "too many idle callbacks");
        const double now = self->now(), wait = rt.toNumber(arg(a, 1));
        self->idles.push_back({self->next_timer++, arg(a, 0), now, wait > 0 ? now + wait : 1e18});
        return Value::number(self->idles.back().id);
    });
    method(g, u"__xwebIdleCancel", 1, [self](Runtime& rt, const Value&, Args a) {
        const int id = static_cast<int>(rt.toIntegerOrInfinity(arg(a, 0)));
        std::erase_if(self->idles, [id](const Idle& i) { return i.id == id; });
        return Value::undefined();
    });
    // The browser's side of fetch() and XMLHttpRequest (script_fetch.cc), which the
    // prelude builds them on.
    method(g, u"__xwebIdb", 1, [self](Runtime&, const Value&, Args a) { return self->askIdb(a); });
    method(g, u"__xwebFetch", 6, [self](Runtime&, const Value&, Args a) { return self->browserFetch(a); });
    // WebSockets the browser carries (script_fetch.cc): the prelude's WebSocket is built on them.
    method(g, u"__xwebSocketOpen", 3, [self](Runtime&, const Value&, Args a) { return self->browserSocketOpen(a); });
    method(g, u"__xwebSocketSend", 2, [self](Runtime&, const Value&, Args a) { return self->browserSocketSend(a); });
    method(g, u"__xwebSocketClose", 3, [self](Runtime&, const Value&, Args a) { return self->browserSocketClose(a); });
    method(g, u"queueMicrotask", 1, [self](Runtime& rt, const Value&, Args a) {
        if (!rt.isCallable(arg(a, 0))) rt.throwError("TypeError", "queueMicrotask needs a function");
        rt.enqueueMicrotask(arg(a, 0));
        return Value::undefined();
    });
    method(g, u"alert", 1, [self](Runtime& rt, const Value&, Args a) {
        if (self->host.console) self->host.console("info", "alert: " + js::utf8(rt.toStringValue(arg(a, 0))));
        return Value::undefined();
    });
    method(g, u"confirm", 1, [](Runtime&, const Value&, Args) { return Value::boolean(false); });
    method(g, u"prompt", 1, [](Runtime&, const Value&, Args) { return Value::null(); });
    method(g, u"print", 0, [](Runtime&, const Value&, Args) { return Value::undefined(); });
    method(g, u"focus", 0, [](Runtime&, const Value&, Args) { return Value::undefined(); });
    method(g, u"blur", 0, [](Runtime&, const Value&, Args) { return Value::undefined(); });
    method(g, u"open", 1, [self](Runtime& rt, const Value&, Args a) {
        // A tab of its own, the browser's to allow; never this window back (no opener here).
        const std::string url = a.empty() || arg(a, 0).isUndefined() ? std::string{} : js::utf8(rt.toStringValue(arg(a, 0)));
        if (!url.empty() && self->host.open_window) self->host.open_window(resolveUrl(self->host.base, url));
        return Value::null();
    });
    Object* perf = rt.newObject();
    method(perf, u"now", 0, [self](Runtime&, const Value&, Args) { return Value::number(self->now()); });
    // mark, measure and the entries are the prelude's.
    rt.put(perf, u"timeOrigin", Value::number(static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count())));
    rt.put(g, u"performance", Value::object(perf));

    // getComputedStyle, from the last layout's styles. Each call is an object on a
    // prototype with a getter per property: a page asks for one or two of them, often
    // of many elements in a loop, and making all of them every time took a third of
    // daum.net's script time. The element is the object's slot.
    static const std::pair<const char*, const char*> kInitial[] = {
        {"content", "normal"}, {"cursor", "auto"}, {"pointer-events", "auto"}, {"transform", "none"},
        {"transform-origin", "50% 50% 0px"}, {"transition", "all 0s ease 0s"}, {"transition-property", "all"},
        {"transition-duration", "0s"}, {"transition-delay", "0s"}, {"transition-timing-function", "ease"},
        {"animation", "none 0s ease 0s 1 normal none running"}, {"animation-name", "none"}, {"animation-duration", "0s"},
        {"animation-delay", "0s"}, {"animation-play-state", "running"}, {"animation-iteration-count", "1"},
        {"user-select", "auto"}, {"box-shadow", "none"}, {"text-shadow", "none"}, {"text-overflow", "clip"},
        {"word-break", "normal"}, {"overflow-wrap", "normal"}, {"word-wrap", "normal"}, {"overflow-x", "visible"},
        {"overflow-y", "visible"}, {"object-fit", "fill"}, {"object-position", "50% 50%"}, {"vertical-align", "baseline"},
        {"text-decoration", "none solid rgb(0, 0, 0)"}, {"text-decoration-line", "none"}, {"outline", "rgb(0, 0, 0) none 0px"},
        {"outline-style", "none"}, {"outline-width", "0px"}, {"resize", "none"}, {"will-change", "auto"}, {"filter", "none"},
        {"backdrop-filter", "none"}, {"clip-path", "none"}, {"mask", "none"}, {"mask-image", "none"}, {"direction", "ltr"},
        {"writing-mode", "horizontal-tb"}, {"list-style-type", "disc"}, {"list-style", "outside none disc"},
        {"table-layout", "auto"}, {"border-collapse", "separate"}, {"background-image", "none"}, {"background-size", "auto"},
        {"background-position", "0% 0%"}, {"background-repeat", "repeat"}, {"background-clip", "border-box"},
        {"border-radius", "0px"}, {"border-top-left-radius", "0px"}, {"border-top-right-radius", "0px"},
        {"border-bottom-left-radius", "0px"}, {"border-bottom-right-radius", "0px"}, {"gap", "normal"}, {"row-gap", "normal"},
        {"column-gap", "normal"}, {"order", "0"}, {"grid-template-columns", "none"}, {"grid-template-rows", "none"},
        {"grid-auto-flow", "row"}, {"aspect-ratio", "auto"}, {"isolation", "auto"}, {"mix-blend-mode", "normal"},
        {"scroll-behavior", "auto"}, {"touch-action", "auto"}, {"appearance", "none"}, {"font-variant", "normal"},
        {"font-stretch", "100%"}, {"text-rendering", "auto"}, {"hyphens", "manual"}, {"tab-size", "8"},
        {"perspective", "none"}, {"backface-visibility", "visible"}, {"contain", "none"}, {"content-visibility", "visible"},
        {"inset", "auto"}, {"clear", "none"}, {"caret-color", "auto"}, {"accent-color", "auto"}, {"color-scheme", "normal"},
        {"-webkit-line-clamp", "none"}, {"-webkit-box-orient", "horizontal"},
        {"grid-template-areas", "none"}, {"grid-template", "none"}, {"grid", "none"}, {"grid-area", "auto"},
        {"grid-row", "auto"}, {"grid-column", "auto"}, {"grid-row-start", "auto"}, {"grid-row-end", "auto"},
        {"grid-column-start", "auto"}, {"grid-column-end", "auto"}, {"grid-auto-rows", "auto"}, {"grid-auto-columns", "auto"},
        {"justify-items", "normal"}, {"justify-self", "auto"}, {"align-content", "normal"}, {"place-items", "normal"},
        {"place-content", "normal"}, {"place-self", "auto"}, {"flex", "0 1 auto"}, {"flex-flow", "row nowrap"},
        {"translate", "none"}, {"rotate", "none"}, {"scale", "none"}, {"text-decoration-color", "rgb(0, 0, 0)"},
        {"text-decoration-style", "solid"}, {"text-underline-offset", "auto"}, {"font", ""}, {"font-feature-settings", "normal"},
        {"font-variant-numeric", "normal"}, {"background", ""}, {"background-attachment", "scroll"},
        {"background-origin", "padding-box"}, {"background-blend-mode", "normal"}, {"border", ""}, {"border-width", ""},
        {"border-style", ""}, {"border-color", ""}, {"border-spacing", "0px 0px"}, {"margin", ""}, {"padding", ""},
        {"overscroll-behavior", "auto"}, {"scroll-snap-type", "none"}, {"scroll-snap-align", "none"}, {"scroll-margin-top", "0px"},
        {"scroll-padding-top", "auto"}, {"scrollbar-width", "auto"}, {"scrollbar-gutter", "auto"}, {"container-type", "normal"},
        {"container-name", "none"}, {"mask-size", "auto"}, {"mask-position", "0% 0%"}, {"mask-repeat", "repeat"},
        {"list-style-position", "outside"}, {"list-style-image", "none"}, {"counter-reset", "none"}, {"counter-increment", "none"},
        {"quotes", "auto"}, {"empty-cells", "show"}, {"caption-side", "top"}, {"unicode-bidi", "normal"},
        {"text-align-last", "auto"}, {"text-wrap", "wrap"}, {"word-spacing", "0px"}, {"line-break", "auto"},
        {"columns", "auto auto"}, {"column-count", "auto"}, {"column-width", "auto"}, {"outline-color", "rgb(0, 0, 0)"},
        {"outline-offset", "0px"}, {"image-rendering", "auto"}, {"animation-direction", "normal"}, {"animation-fill-mode", "none"},
        {"animation-timing-function", "ease"}, {"visibility", "visible"}, {"fill", "rgb(0, 0, 0)"}, {"stroke", "none"},
        {"stroke-width", "1px"}, {"zoom", "1"},
    };
    // What the host gives, in its names.
    static const char* const kHostNames[] = {
        "display", "visibility", "position", "color", "background-color", "align-items", "align-self", "box-sizing",
        "flex-basis", "flex-direction", "flex-grow", "flex-shrink", "flex-wrap", "float", "font-family", "font-size",
        "font-style", "font-weight", "height", "justify-content", "letter-spacing", "line-height", "max-height",
        "max-width", "min-height", "min-width", "opacity", "overflow", "text-align", "text-indent", "text-transform",
        "white-space", "width", "z-index", "top", "right", "bottom", "left",
        "margin-top", "margin-right", "margin-bottom", "margin-left", "padding-top", "padding-right", "padding-bottom", "padding-left",
        "border-top-width", "border-right-width", "border-bottom-width", "border-left-width",
        "border-top-style", "border-right-style", "border-bottom-style", "border-left-style",
        "border-top-color", "border-right-color", "border-bottom-color", "border-left-color",
    };
    // A property's value for the element in a computed style object's slot: the host's,
    // else its initial value, else "".
    const auto computedValue = [self](Runtime& rt, const Value& t, const std::string& name) -> Value {
        Object* o = t.isObject() ? t.asObject() : nullptr;
        Node* n = o && !o->slots.empty() ? self->node(o->slots[0]) : nullptr;
        if (!n) return str("");
        // (A pseudo-element's: "::before color".)
        const bool pseudo = o->slots.size() > 1 && o->slots[1].isString();
        if (self->host.computed_value) {
            if (const auto value = self->host.computed_value(n, pseudo ? js::utf8(o->slots[1].asString()) + " " + name : name)) return str(*value);
        } else if (self->host.computed_style) {
            if (const auto values = self->host.computed_style(n)) {
                if (const auto it = values->find(name); it != values->end()) return str(it->second);
            }
        }
        for (const auto& [k, v] : kInitial)
            if (name == k) return str(v);
        (void)rt;
        return str("");
    };
    Object* computed_proto = rt.newObject();
    {
        std::set<std::string> names(std::begin(kHostNames), std::end(kHostNames));
        for (const auto& [k, v] : kInitial) names.insert(k);
        for (const std::string& name : names) {
            const auto get = [computedValue, name](Runtime& rt, const Value& t, Args) { return computedValue(rt, t, name); };
            accessor(computed_proto, js::utf16(name).c_str(), get);
            const std::string camel = camelName(name);
            if (camel != name) accessor(computed_proto, js::utf16(camel).c_str(), get);
            if (name == "float") accessor(computed_proto, u"cssFloat", get);   // (float is a keyword)
        }
        method(computed_proto, u"getPropertyValue", 1, [computedValue](Runtime& rt, const Value& t, Args args) {
            return computedValue(rt, t, js::utf8(rt.toStringValue(arg(args, 0))));
        });
        method(computed_proto, u"getPropertyPriority", 1, [](Runtime&, const Value&, Args) { return str(""); });
        // Kept alive by the global, out of sight.
        rt.put(g, u"__xwebComputedStyle", Value::object(computed_proto), js::kConfigurable);
        if (!g_local_zone.empty()) rt.put(g, u"__xwebLocalZone", str(g_local_zone), js::kConfigurable);
    }
    method(g, u"getComputedStyle", 1, [self, computed_proto](Runtime& rt, const Value&, Args a) {
        Node* n = self->node(arg(a, 0));
        if (!n || !n->isElement()) rt.throwError("TypeError", "getComputedStyle needs an element");
        Object* o = rt.newObject();
        o->prototype = computed_proto;
        o->slots.push_back(arg(a, 0));
        if (arg(a, 1).isString()) {
            const std::u16string& of = arg(a, 1).asString();
            if (of == u"::before" || of == u":before") o->slots.push_back(Value::string(u"::before"));
            else if (of == u"::after" || of == u":after") o->slots.push_back(Value::string(u"::after"));
        }
        return Value::object(o);
    });
    method(g, u"matchMedia", 1, [self](Runtime& rt, const Value&, Args a) {
        const std::string q = js::utf8(rt.toStringValue(arg(a, 0)));
        Object* m = rt.newObject();
        rt.put(m, u"media", str(q), js::kEnumerable);
        rt.put(m, u"matches", Value::boolean(css::mediaMatches(css::tokenize(q), {self->host.viewport_w, self->host.viewport_h})), js::kEnumerable);
        return Value::object(m);   // (the prelude makes a MediaQueryList of it)
    });
    // atob and btoa: Latin-1 strings and base64.
    method(g, u"btoa", 1, [](Runtime& rt, const Value&, Args a) {
        static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        const std::u16string s = rt.toStringValue(arg(a, 0));
        std::string bytes;
        for (char16_t c : s) {
            if (c > 255) domError(rt, "InvalidCharacterError", "btoa takes Latin-1 only");
            bytes += static_cast<char>(c);
        }
        std::string out;
        for (size_t i = 0; i < bytes.size(); i += 3) {
            const uint32_t v = (static_cast<unsigned char>(bytes[i]) << 16) | (i + 1 < bytes.size() ? static_cast<unsigned char>(bytes[i + 1]) << 8 : 0) |
                               (i + 2 < bytes.size() ? static_cast<unsigned char>(bytes[i + 2]) : 0);
            out += k[v >> 18];
            out += k[(v >> 12) & 63];
            out += i + 1 < bytes.size() ? k[(v >> 6) & 63] : '=';
            out += i + 2 < bytes.size() ? k[v & 63] : '=';
        }
        return str(out);
    });
    method(g, u"atob", 1, [](Runtime& rt, const Value&, Args a) {
        const std::u16string s = rt.toStringValue(arg(a, 0));
        std::u16string out;
        uint32_t acc = 0;
        int bits = 0;
        size_t read = 0;
        for (char16_t c : s) {
            int v;
            if (c >= u'A' && c <= u'Z') v = c - u'A';
            else if (c >= u'a' && c <= u'z') v = c - u'a' + 26;
            else if (c >= u'0' && c <= u'9') v = c - u'0' + 52;
            else if (c == u'+') v = 62;
            else if (c == u'/') v = 63;
            else if (c == u'=' || c == u' ' || c == u'\n' || c == u'\t' || c == u'\r') continue;
            else domError(rt, "InvalidCharacterError", "not base64");
            ++read;
            acc = (acc << 6) | static_cast<uint32_t>(v);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out += static_cast<char16_t>((acc >> bits) & 0xFF);
            }
        }
        if (read % 4 == 1) domError(rt, "InvalidCharacterError", "not base64");   // (one letter over says nothing)
        return Value::string(std::move(out));
    });
    // Storage: per origin (see Impl::stored).
    const std::string origin = [&] {
        const Url u = parseUrl(host.url);
        return u.scheme + "://" + u.authority;
    }();
    for (const char16_t* name : {u"localStorage", u"sessionStorage"}) {
        Object* s = rt.newObject();
        const bool session = name[0] == u's';
        const std::string key = origin + (session ? "#session" : "");
        using Change = Host::StorageChange;
        method(s, u"getItem", 1, [self, key, session](Runtime& rt, const Value&, Args a) {
            const auto name = rt.toStringValue(arg(a, 0));
            auto& m = self->stored(key, session).items;
            const auto it = m.find(name);
            return it == m.end() ? Value::null() : Value::string(it->second);
        });
        method(s, u"setItem", 2, [self, key, session](Runtime& rt, const Value&, Args a) {
            const std::u16string name(rt.toStringValue(arg(a, 0))), value(rt.toStringValue(arg(a, 1)));
            auto& kept = self->stored(key, session);
            const auto it = kept.items.find(name);
            if (it != kept.items.end() && it->second == value) return Value::undefined();
            const size_t units = kept.units - (it == kept.items.end() ? 0 : name.size() + it->second.size()) + name.size() + value.size();
            if (units > (5u << 20) || (it == kept.items.end() && kept.items.size() >= 10'000)) rt.throwError("Error", "QuotaExceededError");
            kept.items.insert_or_assign(name, value);
            kept.units = units;
            self->storageChanged(kept, session, {Change::Set, name, value});
            return Value::undefined();
        });
        method(s, u"removeItem", 1, [self, key, session](Runtime& rt, const Value&, Args a) {
            const std::u16string name(rt.toStringValue(arg(a, 0)));
            auto& kept = self->stored(key, session);
            const auto it = kept.items.find(name);
            if (it == kept.items.end()) return Value::undefined();
            kept.units -= name.size() + it->second.size();
            kept.items.erase(it);
            self->storageChanged(kept, session, {Change::Remove, name, {}});
            return Value::undefined();
        });
        method(s, u"clear", 0, [self, key, session](Runtime&, const Value&, Args) {
            auto& kept = self->stored(key, session);
            if (kept.items.empty()) return Value::undefined();
            kept.items.clear();
            kept.units = 0;
            self->storageChanged(kept, session, {Change::Clear, {}, {}});
            return Value::undefined();
        });
        method(s, u"key", 1, [self, key, session](Runtime& rt, const Value&, Args a) {
            const double i = rt.toIntegerOrInfinity(arg(a, 0));
            auto& m = self->stored(key, session).items;
            if (i < 0 || i >= static_cast<double>(m.size())) return Value::null();
            auto it = m.begin();
            std::advance(it, static_cast<long>(i));
            return Value::string(it->first);
        });
        accessor(s, u"length", [self, key, session](Runtime&, const Value&, Args) {
            return Value::number(static_cast<double>(self->stored(key, session).items.size()));
        });
        rt.put(g, name, Value::object(s));
    }

    // Event targets: window and nodes.
    for (Object* o : {proto_target, g}) {
        method(o, u"addEventListener", 2, [self](Runtime&, const Value& t, Args a) {
            Object* target = t.isObject() ? t.asObject() : self->rt.global();
            self->addListener(target, arg(a, 0), arg(a, 1), arg(a, 2));
            return Value::undefined();
        });
        method(o, u"removeEventListener", 2, [self](Runtime&, const Value& t, Args a) {
            Object* target = t.isObject() ? t.asObject() : self->rt.global();
            self->removeListener(target, arg(a, 0), arg(a, 1), arg(a, 2));
            return Value::undefined();
        });
        method(o, u"dispatchEvent", 1, [self](Runtime& rt, const Value& t, Args a) {
            if (!arg(a, 0).isObject()) rt.throwError("TypeError", "dispatchEvent needs an event");
            Object* target = t.isObject() ? t.asObject() : self->rt.global();
            Object* ev = arg(a, 0).asObject();
            rt.put(ev, u"isTrusted", Value::boolean(false), js::kEnumerable);
            // A click that's a MouseEvent does what one does (how a script saves a file: a click
            // sent to a link it made).
            if (Node* n = self->node(t); n && n->type == NodeType::Element) {
                bool mouse = false;
                for (const Object* p = ev->prototype; p && !mouse; p = p->prototype) mouse = p == self->event_protos[u"MouseEvent"];
                if (mouse && rt.toStringValue(rt.get(Value::object(ev), u"type")) == u"click") {
                    bool go_on = true;
                    self->clickByScript(n, [&] { return go_on = self->dispatch(target, ev); });
                    return Value::boolean(go_on);
                }
            }
            return Value::boolean(self->dispatch(target, ev));
        });
    }
    // Event and friends.
    method(proto_event, u"initEvent", 3, [](Runtime& rt, const Value& t, Args a) {
        if (!t.isObject()) return Value::undefined();
        Object* o = t.asObject();
        rt.put(o, u"type", Value::string(rt.toString(arg(a, 0))), js::kEnumerable);
        rt.put(o, u"bubbles", Value::boolean(rt.toBoolean(arg(a, 1))), js::kEnumerable);
        rt.put(o, u"cancelable", Value::boolean(rt.toBoolean(arg(a, 2))), js::kEnumerable);
        return Value::undefined();
    });
    method(proto_event, u"preventDefault", 0, [self](Runtime&, const Value& t, Args) {
        if (t.isObject()) self->preventDefault(t.asObject());
        return Value::undefined();
    });
    method(proto_event, u"stopPropagation", 0, [self](Runtime&, const Value& t, Args) {
        if (t.isObject()) t.asObject()->define(PropertyKey(self->stop_flag), {Value::boolean(true)});
        return Value::undefined();
    });
    method(proto_event, u"stopImmediatePropagation", 0, [self](Runtime&, const Value& t, Args) {
        if (t.isObject()) t.asObject()->define(PropertyKey(self->stop_now_flag), {Value::boolean(true)});
        return Value::undefined();
    });
    // What it goes through, while it does (closed shadow trees only seen from inside).
    method(proto_event, u"composedPath", 0, [self](Runtime& rt, const Value& t, Args) {
        std::vector<Value> out;
        const auto it = std::find_if(self->dispatching.rbegin(), self->dispatching.rend(), [&](const auto* p) { return t.isObject() && p->event == t.asObject(); });
        if (it == self->dispatching.rend()) return Value::object(rt.newArray());
        const Node* from = (*it)->steps[(*it)->at].node;
        for (const auto& step : (*it)->steps) {
            bool hidden = false;
            for (const Node* r = step.node ? step.node->containingShadowRoot() : nullptr; r && !hidden; r = r->shadow_host->containingShadowRoot())
                hidden = !r->shadow_open && !isOrHolds(r, from);
            if (!hidden) out.push_back(Value::object(step.object));
        }
        return Value::object(rt.newArray(std::move(out)));
    });
    // Each type of event has a prototype of its own, on the one it's a kind of (a click isn't
    // `instanceof KeyboardEvent`, and MouseEvent.prototype has clientX). What's on them is
    // the prelude's.
    for (auto [name, above] : std::initializer_list<std::pair<const char16_t*, const char16_t*>>{
             {u"Event", nullptr}, {u"CustomEvent", u"Event"}, {u"UIEvent", u"Event"}, {u"MouseEvent", u"UIEvent"}, {u"KeyboardEvent", u"UIEvent"},
             {u"FocusEvent", u"UIEvent"}, {u"InputEvent", u"UIEvent"}, {u"CompositionEvent", u"UIEvent"}, {u"TouchEvent", u"UIEvent"},
             {u"PointerEvent", u"MouseEvent"}, {u"WheelEvent", u"MouseEvent"}, {u"DragEvent", u"MouseEvent"}, {u"PromiseRejectionEvent", u"Event"},
             {u"ErrorEvent", u"Event"}, {u"MessageEvent", u"Event"}, {u"ProgressEvent", u"Event"}, {u"PopStateEvent", u"Event"},
             {u"HashChangeEvent", u"Event"}, {u"StorageEvent", u"Event"}, {u"TransitionEvent", u"Event"}, {u"AnimationEvent", u"Event"},
             {u"SubmitEvent", u"Event"}, {u"ClipboardEvent", u"Event"}, {u"PageTransitionEvent", u"Event"}, {u"BeforeUnloadEvent", u"Event"},
             {u"ToggleEvent", u"Event"}, {u"FormDataEvent", u"Event"}, {u"SecurityPolicyViolationEvent", u"Event"}}) {
        Object* proto = above ? rt.newObject(event_protos[above]) : proto_event;
        event_protos[name] = proto;
        Object* c = rt.newFunction(name, 1, [self, proto](Runtime& rt, const Value&, Args a) {
            Object* e = self->makeEvent(rt.toStringValue(arg(a, 0)), false, false);
            e->prototype = proto;
            if (Object* nt = rt.construct_target)   // (a class that extends it)
                if (const Value p = rt.get(Value::object(nt), u"prototype"); p.isObject()) e->prototype = p.asObject();
            rt.put(e, u"isTrusted", Value::boolean(false), js::kEnumerable);
            if (arg(a, 1).isObject()) {
                Object* init = rt.toObject(arg(a, 1));
                for (const PropertyKey& k : init->ownKeys()) rt.put(e, k, rt.get(init, k, arg(a, 1)), js::kDefaultFlags);
            }
            return Value::object(e);
        }, true);
        rt.put(c, u"prototype", Value::object(proto), 0);
        rt.put(proto, u"constructor", Value::object(c), js::kWritable | js::kConfigurable);
        if (above) c->prototype = rt.get(Value::object(g), above).asObject();
        rt.put(g, name, Value::object(c), js::kWritable | js::kConfigurable);
    }
    // A DOMTokenList over an element's attribute; the one it had, up to date, if given that.
    method(g, u"__xwebTokens", 3, [self](Runtime& rt, const Value&, Args a) -> Value {
        Object* list = arg(a, 2).isObject() ? arg(a, 2).asObject() : nullptr;
        if (!list || list->host_kind != kClassListWrapper) {
            Node* el = self->thisElement(arg(a, 0));
            list = rt.allocate<Object>(self->proto_classlist);
            list->host = el;
            list->host_kind = kClassListWrapper;
            list->define(tokensAttrKey(), {Value::string(rt.toStringValue(arg(a, 1))), nullptr, nullptr, 0});
            // (And the element, which stays while its list does.)
            static const PropertyKey k_of(std::u16string(1, js::kPrivateMark) + u"#element" + js::kPrivateMark);
            list->define(k_of, {arg(a, 0), nullptr, nullptr, 0});
        }
        self->showTokens(list);
        return Value::object(list);
    });
    // What a script animates of an element (the prelude's Element.animate, which keeps the
    // time): (el, id) none by that id any more; (el, id, "@keyframes ...", easing, duration,
    // delay, iterations, direction 0-3, fill 1 forwards | 2 backwards, paused, how far in).
    // In seconds.
    method(g, u"__xwebMotion", 11, [self](Runtime& rt, const Value&, Args a) -> Value {
        Node* el = self->thisElement(arg(a, 0));
        const std::string id = "\x01motion-" + std::to_string(static_cast<int64_t>(rt.toNumber(arg(a, 1))));
        auto now = el->motions() ? std::make_shared<ScriptMotions>(*el->motions()) : std::make_shared<ScriptMotions>();
        const auto had = std::find_if(now->list.begin(), now->list.end(), [&](const ScriptMotions::One& o) { return o.spec.name == id; });
        if (a.size() < 3) {
            if (had == now->list.end()) return Value::undefined();
            now->list.erase(had);
        } else {
            ScriptMotions::One o;
            css::Stylesheet sheet = css::parseStylesheet(js::utf8(rt.toStringValue(arg(a, 2))));
            if (!sheet.keyframes.empty()) o.frames = std::move(sheet.keyframes.front());
            AnimationSpec& s = o.spec;
            s.name = id;
            s.scripts = true;
            s.easing.kind = Easing::Kind::Linear;
            for (const css::Declaration& d : css::parseDeclarations("animation-timing-function:" + js::utf8(rt.toStringValue(arg(a, 3))))) {
                size_t i = 0;
                while (i < d.value.size() && d.value[i].type == css::TokenType::Whitespace) ++i;
                if (Easing e; easingAt(d.value, i, e) && e.kind != Easing::Kind::Linear) s.over = e;
            }
            const auto number = [&](size_t i) { const double v = rt.toNumber(arg(a, i)); return std::isnan(v) ? 0.0 : v; };
            s.duration = static_cast<float>(std::max(0.0, number(4)));
            s.delay = static_cast<float>(number(5));
            s.iterations = static_cast<float>(std::max(0.0, number(6)));
            s.direction = static_cast<AnimationSpec::Direction>(std::clamp(static_cast<int>(number(7)), 0, 3));
            const int fill = static_cast<int>(number(8));
            s.fill_forwards = fill & 1;
            s.fill_backwards = fill & 2;
            s.paused = rt.toBoolean(arg(a, 9));
            s.held = number(10);
            s.began = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() - s.held;
            if (had != now->list.end()) *had = std::move(o);
            else now->list.push_back(std::move(o));
            if (now->list.size() > 32) now->list.erase(now->list.begin());
        }
        static std::atomic<uint32_t> serial{0};
        if (now->list.empty()) el->makeRare().motions.reset(), el->motions_serial = 0;
        else {
            el->makeRare().motions = std::move(now);
            if (!(el->motions_serial = ++serial)) el->motions_serial = ++serial;
        }
        self->attributeChanged(el, "");
        return Value::undefined();
    });
    method(g, u"__xwebMoves", 1, [](Runtime& rt, const Value&, Args a) -> Value { return Value::boolean(movingBits(js::utf8(rt.toStringValue(arg(a, 0)))) != 0); });
    // What's selected in a field, [anchor, caret] in UTF-16 units, or null when it never had the
    // caret; with two numbers, that is. (The prelude's selectionStart and the rest.)
    method(g, u"__xwebCaret", 3, [self](Runtime& rt, const Value&, Args a) -> Value {
        FormState* forms = self->host.forms;
        Node* n = self->node(arg(a, 0));
        if (!forms || !n || !isTypedInto(controlKind(n))) return Value::null();
        const std::string text = forms->value(n);
        if (arg(a, 1).isUndefined()) {
            const auto s = forms->selection(n);
            if (!s) return Value::null();
            const auto units = [&](size_t at) { return Value::number(static_cast<double>(js::utf16(text.substr(0, at)).size())); };
            return Value::object(rt.newArray({units(s->anchor), units(s->caret)}));
        }
        const std::u16string wide = js::utf16(text);
        const auto bytes = [&](const Value& v) {
            size_t at = static_cast<size_t>(std::clamp(rt.toIntegerOrInfinity(v), 0.0, static_cast<double>(wide.size())));
            if (at > 0 && at < wide.size() && wide[at] >= 0xDC00 && wide[at] < 0xE000) --at;   // (not inside a pair)
            return js::utf8(wide.substr(0, at)).size();
        };
        const size_t anchor = bytes(arg(a, 1));
        forms->setSelection(n, {anchor, bytes(arg(a, 2))});
        self->selectionMoved(n);
        if (forms->focused == n && self->inDocument(n)) self->dirty.attribute(n);
        return Value::undefined();
    });
    // A file input's files: (el, the version had) gives [version, [name, type, modified, bytes]...],
    // or nothing if those are had; and (el, 0, [[...]...]) gives it these, and says the version.
    method(g, u"__xwebFiles", 3, [self](Runtime& rt, const Value&, Args a) -> Value {
        FormState* forms = self->host.forms;
        Node* n = self->node(arg(a, 0));
        if (!forms || !n) return Value::undefined();
        if (arg(a, 2).isObject()) {
            std::vector<ChosenFile> files;
            const auto count = static_cast<uint32_t>(std::clamp(rt.toNumber(rt.get(arg(a, 2), u"length")), 0.0, 10000.0));
            const auto at = [&](const Value& v, uint32_t i) { return rt.get(v, PropertyKey(Runtime::numberToString(i))); };
            for (uint32_t i = 0; i < count; ++i) {
                const Value f = at(arg(a, 2), i);
                std::string bytes;
                (void)rt.bufferBytes(at(f, 3), bytes);
                files.push_back({js::utf8(rt.toStringValue(at(f, 0))), js::utf8(rt.toStringValue(at(f, 1))), static_cast<int64_t>(rt.toIntegerOrInfinity(at(f, 2))),
                                 std::make_shared<const std::string>(std::move(bytes))});
            }
            forms->setFiles(n, std::move(files));
            if (self->inDocument(n)) self->dirty.attribute(n);
            return Value::number(static_cast<double>(forms->filesVersion(n)));
        }
        const auto version = static_cast<double>(forms->filesVersion(n));
        if (arg(a, 1).isNumber() && rt.toNumber(arg(a, 1)) == version) return Value::undefined();
        std::vector<Value> out{Value::number(version)};
        const auto str = [](const std::string& s) { return Value::string(js::utf16(s)); };
        for (const ChosenFile& f : forms->files(n))
            out.push_back(Value::object(rt.newArray({str(f.name), str(f.type), Value::number(static_cast<double>(f.modified_ms)), Value::object(rt.newArrayBuffer(f.bytes ? *f.bytes : std::string{}))})));
        return Value::object(rt.newArray(std::move(out)));
    });
    // Constructors for instanceof checks; they can't be called.
    const auto iface = [&](const char16_t* name, Object* proto) {
        Object* c = rt.newFunction(name, 0, [](Runtime& rt, const Value&, Args) -> Value { rt.throwError("TypeError", "Illegal constructor"); }, true);
        rt.put(c, u"prototype", Value::object(proto), 0);
        if (!proto->own(PropertyKey(rt.sym_to_string_tag))) rt.put(proto, PropertyKey(rt.sym_to_string_tag), Value::string(name), js::kConfigurable);
        rt.put(proto, u"constructor", Value::object(c));
        rt.put(g, name, Value::object(c));
    };
    {
        // new EventTarget(), and classes that extend it, get the same listener machinery.
        Object* c = rt.newFunction(u"EventTarget", 0, [this](Runtime& rt, const Value&, Args) -> Value {
            Object* nt = rt.construct_target;
            if (!nt) rt.throwError("TypeError", "EventTarget must be made with new");
            const Value p = rt.get(Value::object(nt), u"prototype");
            return Value::object(rt.newObject(p.isObject() ? p.asObject() : proto_target));
        }, true);
        rt.put(c, u"prototype", Value::object(proto_target), 0);
        rt.put(proto_target, u"constructor", Value::object(c));
        rt.put(g, u"EventTarget", Value::object(c));
    }
    // NodeList and HTMLCollection: our lists are arrays, so their prototype inherits
    // Array's; pages test instanceof and add forEach to it.
    proto_nodelist = rt.list_prototypes[0] = rt.newObject(rt.array_prototype);
    method(proto_nodelist, u"item", 1, [](Runtime& r, const Value& t, Args a) {
        const Value v = r.get(t, PropertyKey(Runtime::numberToString(r.toIntegerOrInfinity(arg(a, 0)))));
        return v.isUndefined() ? Value::null() : v;
    });
    // HTMLCollection's lookup by id, then by name (on NodeLists too: they share a prototype).
    method(proto_nodelist, u"namedItem", 1, [self](Runtime& r, const Value& t, Args a) {
        const std::string key = js::utf8(r.toStringValue(arg(a, 0)));
        if (key.empty()) return Value::null();
        const double n = r.toNumber(r.get(t, u"length"));
        Value by_name = Value::null();
        for (double i = 0; i < n && i < 1e7; ++i) {
            const Value v = r.get(t, PropertyKey(Runtime::numberToString(i)));
            Node* e = self->node(v);
            if (!e || !e->isElement()) continue;
            if (const std::string* id = e->attr("id"); id && *id == key) return v;
            if (by_name.isNull())
                if (const std::string* nm = e->attr("name"); nm && *nm == key) by_name = v;
        }
        return by_name;
    });
    proto_attrmap = rt.list_prototypes[1] = rt.newObject(rt.array_prototype);
    method(proto_attrmap, u"getNamedItem", 1, [](Runtime& r, const Value& m, Args a) {
        const Value v = r.get(m, PropertyKey(*r.toString(arg(a, 0))));
        return v.isObject() ? v : Value::null();
    });
    method(proto_attrmap, u"item", 1, [](Runtime& r, const Value& m, Args a) {
        const Value v = r.get(m, PropertyKey(Runtime::numberToString(r.toIntegerOrInfinity(arg(a, 0)))));
        return v.isObject() ? v : Value::null();
    });
    proto_attr = rt.newObject();
    iface(u"NamedNodeMap", proto_attrmap);
    iface(u"Attr", proto_attr);
    iface(u"NodeList", proto_nodelist);
    iface(u"HTMLCollection", proto_nodelist);
    iface(u"Node", proto_node);
    iface(u"Element", proto_element);
    iface(u"Document", proto_document);
    iface(u"HTMLDocument", proto_document);
    iface(u"Text", proto_text);
    iface(u"CharacterData", proto_text);
    iface(u"CSSStyleDeclaration", proto_style);
    iface(u"DOMTokenList", proto_classlist);
    // Node's constants on the interface too (ShadyDOM reads Node.DOCUMENT_FRAGMENT_NODE
    // for its roots' nodeType).
    for (auto [name, value] : kNodeConstants) rt.put(rt.get(Value::object(g), u"Node").asObject(), name, Value::number(value), 0);
}

void PageScript::Impl::install() {
    listeners = rt.newSymbol(u"listeners");
    stop_flag = rt.newSymbol(u"stop");
    stop_now_flag = rt.newSymbol(u"stopNow");
    proto_target = rt.newObject();
    proto_node = rt.newObject(proto_target);
    proto_element = rt.newObject(proto_node);
    proto_document = rt.newObject(proto_node);
    proto_text = rt.newObject(proto_node);
    proto_event = rt.newObject();
    proto_rect = rt.newObject();
    rt.put(rt.global(), u"__xwebRectProto", Value::object(proto_rect), js::kConfigurable);
    proto_style = rt.newObject();
    proto_classlist = rt.newObject();
    rt.setConsole([this](std::string_view level, const std::string& text) {
        if (host.console) host.console(level, text);
    });
    rt.setErrorReporter([this](const std::string& message) { report(message); });
    rt.uncaught_error = [this](const Value& thrown) { uncaught(thrown); };
    // "unhandledrejection" at the window; preventDefault() means it's been seen to.
    rt.unhandled_rejection = [this](const Value& promise, const Value& reason) {
        return !fire(nullptr, u"unhandledrejection", false, true, [&](Object* e) {
            rt.put(e, u"promise", promise, js::kEnumerable | js::kConfigurable);
            rt.put(e, u"reason", reason, js::kEnumerable | js::kConfigurable);
        });
    };
    rt.base_url = host.base;
    rt.on_breathe = host.breathe;
    rt.on_collecting = host.collecting;
    rt.setModuleLoader([this](const std::string& url, std::function<void(js::ModuleSource)> done) {
        if (std::optional<std::string> got = source ? source(url) : std::nullopt) {
            done(js::ModuleSource{true, std::move(*got), {}});
            return;
        }
        // A blob: URL's module, from the Blob it was made of (remix.run's import-map
        // polyfill rewrites each module into one).
        if (url.starts_with("blob:")) {
            js::ModuleSource src;
            if (std::optional<std::string> text = blobText(url)) {
                src.ok = true;
                src.source = std::move(*text);
            }
            if (src.ok || !host.worker) {   // (a worker's: its page may have made it)
                if (!src.ok) src.error = "no such blob";
                done(std::move(src));
                return;
            }
        }
        if (std::string body, type; decodeDataUrl(url, body, type)) {   // (written into its address)
            js::ModuleSource src;
            src.ok = true;
            src.source = std::move(body);
            done(std::move(src));
            return;
        }
        if (!host.fetch_script) {
            done(js::ModuleSource{false, {}, "couldn't fetch it"});
            return;
        }
        // Not fetched ahead: ask for it, and carry on as a task of its own when it comes.
        host.fetch_script(url, "utf-8", true, [this, done](std::optional<std::string> got) {
            js::ModuleSource src;
            if (got) {
                src.ok = true;
                src.source = std::move(*got);
            } else {
                src.error = "couldn't fetch it";
            }
            rt.setStepBudget(kTaskBudget);
            task([&] { done(std::move(src)); });
            drainMicrotasks();
        });
    });
    installNode();
    installElement();
    installDocument();
    installWindow();
    installDom();
    installCanvas();
    installWebGL();
    installWorkers();
    installAudio();
    inbox->wake = host.wake;
    // What's written in JavaScript itself (URL, URLSearchParams).
    const Runtime::Result prelude = rt.evaluate(kScriptPrelude, "prelude");
    if (!prelude.ok) report("the script prelude failed: " + prelude.error);
    {
        const Runtime::Result idb = rt.evaluate(kIdbPrelude, "prelude");
        if (!idb.ok) report("the IndexedDB prelude failed: " + idb.error);
    }
    // The window's values are accessors to pages that ask (Transcend's consent manager, on
    // pytorch.org, takes document's and closed's getters). They're kept as values, read all
    // the time, with the getter beside them.
    if (!host.worker) {
        Object* g = rt.global();
        for (const char16_t* name : {u"window", u"self", u"document", u"top", u"parent", u"frames", u"opener", u"frameElement", u"closed", u"origin",
                                     u"isSecureContext", u"name", u"history", u"navigator", u"screen", u"performance", u"crypto"}) {
            js::Property* own = g->own(PropertyKey(name));
            if (!own || (own->flags & js::kAccessor)) continue;
            js::Property p = *own;
            p.getter = rt.newFunction(u"get " + std::u16string(name), 0, [name](Runtime& rt, const Value& t, Args) {
                return rt.get(t.isObject() ? t : Value::object(rt.global()), name);
            });
            if (p.flags & js::kWritable)
                p.setter = rt.newFunction(u"set " + std::u16string(name), 1, [name](Runtime& rt, const Value& t, Args a) {
                    rt.put(t.isObject() ? t.asObject() : rt.global(), name, arg(a, 0));
                    return Value::undefined();
                });
            g->define(PropertyKey(name), p);
        }
    }
    // XWEB_EARLY=<script>: for finding what a page does, run before any of its own.
    // (XWEB_FRAME_EARLY: the same in its frames.)
    if (const char* early = host.worker ? nullptr : std::getenv(host.framed ? "XWEB_FRAME_EARLY" : "XWEB_EARLY")) {
        const Runtime::Result r = rt.evaluate(early, "early");
        if (!r.ok) report("XWEB_EARLY failed: " + r.error);
    }
}

// ── The public face ───────────────────────────────────────────────────────────

void PageScript::setLanguage(std::string_view language) { g_language = shared::webLanguage(language); }

PageScript::PageScript(Document& doc, Host host) : impl_(std::make_unique<Impl>(doc, std::move(host))) {
    if (impl_->host.forms) impl_->host.forms->scripted = true;
    setQueryForms(impl_->host.forms);
    impl_->install();
}

PageScript::~PageScript() {
    if (impl_ && queryForms() == impl_->host.forms) setQueryForms(nullptr);
}

void PageScript::run(const std::function<std::optional<std::string>(const std::string&)>& source) {
    begin(source);
    while (!runSome(1e9)) {}
}

void PageScript::begin(const std::function<std::optional<std::string>(const std::string&)>& source) {
    Impl& s = *impl_;
    s.source = source;
    std::vector<Node*> scripts;
    std::vector<Node*> todo{s.doc.root()};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (n->isHtml("script")) scripts.push_back(n);
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
    }
    // Import maps first: every module specifier goes through them.
    for (Node* n : scripts) {
        const std::string* type = n->attr("type");
        if (type && lower(Impl::trimmed(*type)) == "importmap" && !s.rt.import_map.add(n->textContent(), s.host.base))
            s.report("an import map that isn't valid JSON was ignored");
    }
    s.in_order.insert(scripts.begin(), scripts.end());   // (the parser's)
    // Parser-blocking scripts in order, then the deferred ones (modules, defer), then the
    // async ones: whenever they come, so never before the page's own (Hani's waited 2 s
    // for an ad's).
    for (Node* n : scripts)
        if (!Impl::deferred(n)) s.to_run.push_back(n);
    for (Node* n : scripts)
        if (Impl::deferred(n) && !Impl::isAsync(n)) s.to_run.push_back(n);
    for (Node* n : scripts)
        if (Impl::isAsync(n)) {
            s.to_run.push_back(n);
            if (s.host.fetch_script) s.load_scripts.insert(n);
        }
}

bool PageScript::runSome(double ms) {
    Impl& s = *impl_;
    const double start = s.now();
    s.parsing = true;
    while (!s.to_run.empty()) {
        Node* n = s.to_run.front();
        // One with a src that isn't here (one a script wrote, or still on its way): waited
        // for, as a parser waits, before what follows it runs (for so long at most).
        const std::string* src = s.host.fetch_script && !Impl::isModule(n) && !Impl::isAsync(n) && Impl::runnable(n) ? n->attr("src") : nullptr;
        const std::string url = src ? resolveUrl(s.host.base, *src) : std::string{};
        const bool written = src && s.written_while_parsing.count(n) && !Impl::deferred(n);
        const bool coming = src && !written && s.host.script_coming && (s.waiting_for == url || s.host.script_coming(url));
        if ((written || coming) && std::find(s.ran.begin(), s.ran.end(), n) == s.ran.end()) {
            const bool have = s.waited.count(url) || (s.source && s.source(url));
            if (!have) {
                if (s.waiting_for != url) {
                    s.waiting_for = url;
                    s.waiting_since = s.now();
                    const std::string* cs = n->attr("charset");
                    std::weak_ptr<bool> alive = s.alive;
                    Impl* self = &s;
                    s.host.fetch_script(url, cs ? *cs : std::string{}, false, [self, alive, url](std::optional<std::string> body) {
                        if (alive.expired()) return;
                        self->waited[url] = std::move(body);
                        // (Nothing of the page has changed: marked so, all of it was styled and
                        // laid out for each of bbc.com's 23 scripts as it came.)
                        if (self->waiting_for == url) self->waiting_for.clear();
                    });
                    return false;
                }
                if (s.now() - s.waiting_since < (written ? 10000 : 30000)) return false;
                s.waiting_for.clear();
                s.waited[url] = std::nullopt;   // (gave up: as if it failed)
            }
        }
        s.to_run.pop_front();
        s.runScript(n);
        if (s.now() - start >= ms) return false;
    }
    s.parsing = false;
    s.ready_state = "interactive";
    s.fire(s.doc.root(), u"readystatechange", false, false);
    s.fire(s.doc.root(), u"DOMContentLoaded", true, false);
    s.focusAsAsked();
    if (s.host.image_pending || !s.load_scripts.empty()) {
        // When its pictures and async scripts are here (tick()), however they turn out; not
        // for ever, though.
        std::vector<Node*> todo{s.doc.root()};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (s.host.image_pending && n->isHtml("img") && !loadsLazily(n))
                if (const auto src = imageSourceOf(n, {s.host.viewport_w, s.host.viewport_h})) s.load_images.insert(resolveUrl(s.host.base, *src));
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
        s.load_waits = true;
        s.load_by = s.now() + 3000;
    } else {
        s.sayLoaded();
    }
    s.collect();
    return true;
}

bool PageScript::Impl::firePointer(Node* target, const std::u16string& type, bool bubbles, float page_x, float page_y, int buttons, Node* related, bool cancelable) {
    const auto at = scrolledAt(target);
    const float sx = at.x, sy = at.y;
    const bool is_pointer = type.starts_with(u"pointer") || type == u"gotpointercapture" || type == u"lostpointercapture";
    const bool moves = type == u"pointermove" || type == u"mousemove";
    return fire(target, type, bubbles, cancelable, [&](Object* e) {
        for (auto [k, v] : std::initializer_list<std::pair<const char16_t*, double>>{
                 {u"clientX", page_x - sx}, {u"clientY", page_y - sy}, {u"x", page_x - sx}, {u"y", page_y - sy}, {u"pageX", page_x}, {u"pageY", page_y},
                 {u"screenX", page_x - sx}, {u"screenY", page_y - sy}, {u"movementX", moves ? pointer.moved_x : 0}, {u"movementY", moves ? pointer.moved_y : 0},
                 {u"button", static_cast<double>(pointer_button < 0 && type.starts_with(u"mouse") ? 0 : pointer_button)}, {u"buttons", static_cast<double>(buttons)}, {u"detail", type == u"click" || type == u"dblclick" || ((type == u"mousedown" || type == u"mouseup") && pointer_button == 0) ? presses.count : type.starts_with(u"mouse") && pointer_button > 0 ? 1 : 0}})
            rt.put(e, k, Value::number(v), js::kEnumerable | js::kConfigurable);
        for (auto [k, bit] : std::initializer_list<std::pair<const char16_t*, uint32_t>>{{u"shiftKey", 1}, {u"ctrlKey", 2}, {u"altKey", 4}, {u"metaKey", 8}})
            rt.put(e, k, Value::boolean(pointer.modifiers & bit), js::kEnumerable | js::kConfigurable);
        rt.put(e, u"relatedTarget", related ? wrap(related) : Value::null(), js::kEnumerable | js::kConfigurable);
        if (is_pointer) {
            rt.put(e, u"pointerId", Value::number(1), js::kEnumerable | js::kConfigurable);
            rt.put(e, u"pointerType", str("mouse"), js::kEnumerable | js::kConfigurable);
            rt.put(e, u"isPrimary", Value::boolean(true), js::kEnumerable | js::kConfigurable);
            rt.put(e, u"pressure", Value::number(buttons ? 0.5 : 0), js::kEnumerable | js::kConfigurable);
        }
    });
}

// Who has the pointer now, and told of it, before the next of its events.
void PageScript::Impl::settleCapture(float page_x, float page_y) {
    for (int i = 0; i < 4 && (pointer.captured != pointer.wanted || (pointer.captured && !stillThere(pointer.captured))); ++i) {
        if (pointer.wanted && !stillThere(pointer.wanted)) pointer.wanted = nullptr;
        if (Node* had = std::exchange(pointer.captured, nullptr)) {
            if (!stillThere(had)) had = doc.documentElement();
            firePointer(had, u"lostpointercapture", true, page_x, page_y, pointer.buttons, nullptr, false);
        }
        if (pointer.wanted && stillThere(pointer.wanted)) {
            pointer.captured = pointer.wanted;
            firePointer(pointer.captured, u"gotpointercapture", true, page_x, page_y, pointer.buttons, nullptr, false);
        }
    }
}

void PageScript::setModifiers(uint32_t modifiers) { impl_->pointer.modifiers = modifiers & 15; }
bool PageScript::pointerHeld() const { return impl_->pointer.buttons != 0; }

bool PageScript::click(Node* target, float page_x, float page_y) {
    impl_->user_acted = true;
    impl_->rt.putOffGc();   // (what it starts is waited for)
    // (While the pointer's held it isn't over anything: nothing there is clicked by it.)
    const bool held = impl_->pointer.locked != nullptr;
    if (held) target = impl_->pointer.locked;
    if (!target) return true;
    // (By a key, it's no press of the pointer's.)
    const bool pressed = std::exchange(impl_->presses.let_go, false);
    if (!pressed) impl_->presses.count = 0;
    const bool go_on = impl_->clicked(target, [&] { return impl_->firePointer(target, u"click", true, page_x, page_y, impl_->pointer.buttons, nullptr, true); });
    if (pressed && impl_->presses.count % 2 == 0 && impl_->connected(target))
        impl_->firePointer(target, u"dblclick", true, page_x, page_y, impl_->pointer.buttons, nullptr, true);
    return go_on && !held;
}

namespace {
const Node* above(const Node* n) { return n->parent ? n->parent : n->shadow_host; }
// What a click at `n` is for: a control or a link it's in, or a label's control (`by_label`).
const Node* clickedFor(const Node* n, bool& by_label) {
    by_label = false;
    for (const Node* a = n; a; a = above(a)) {
        if (const ControlKind k = controlKind(a); k != ControlKind::None && k != ControlKind::Hidden) return a;
        if ((a->isHtml("a") || a->isHtml("area")) && a->attr("href")) return a;
        if (a->isHtml("label")) {
            by_label = true;
            return labelledControl(a);
        }
    }
    return nullptr;
}
}  // namespace

bool PageScript::Impl::clicked(Node* n, const std::function<bool()>& tell) {
    const ControlKind kind = controlKind(n);
    const bool box = (kind == ControlKind::Checkbox || kind == ControlKind::Radio) && host.forms && !isDisabled(n);
    const bool was = box && host.forms->checked(n);
    const Node* other = nullptr;   // the radio button of its group that was chosen
    if (box) {
        if (kind == ControlKind::Radio && !was) other = host.forms->chosenOf(n);
        if (kind == ControlKind::Checkbox) rt.set(wrap(n), u"indeterminate", Value::boolean(false), false);
        host.forms->activate(n);
        dirty = true;
    }
    const bool go_on = tell();
    if (box && !go_on) {
        host.forms->setChecked(n, was);
        if (other) host.forms->setChecked(other, true);
        dirty = true;
    } else if (box && (kind == ControlKind::Checkbox || !was) && connected(n)) {
        if (clicking.empty()) host.forms->touch(n);   // (not a script's click())
        fire(n, u"input", true, false);
        fire(n, u"change", true, false);
    }
    if (!go_on || box) return go_on;
    bool by_label = false;
    Node* control = const_cast<Node*>(clickedFor(n, by_label));
    if (!by_label || !control || isDisabled(control)) return true;
    return clicked(control, [&] { return fire(control, u"click", true, true); });
}

void PageScript::Impl::clickByScript(Node* n, const std::function<bool()>& tell) {
    if (std::ranges::find(clicking, n) != clicking.end()) return;
    clicking.push_back(n);
    const bool go_on = clicked(n, tell);
    std::erase(clicking, n);
    if (!go_on) return;
    bool by_label = false;
    Node* on = const_cast<Node*>(clickedFor(n, by_label));
    const ControlKind kind = on ? controlKind(on) : ControlKind::None;
    if (kind != ControlKind::None && isDisabled(on)) return;
    if (kind == ControlKind::Checkbox || kind == ControlKind::Radio) return;   // (done)
    if (kind == ControlKind::Reset) {
        if (const Node* form = formOwner(on)) resetForm(const_cast<Node*>(form));
        return;
    }
    if (by_label && isTypedInto(kind)) {
        if (host.focus) host.focus(on);
        return;
    }
    if (host.activate) host.activate(on ? on : n);
}

void PageScript::Impl::resetForm(Node* form) {
    if (!host.forms || std::ranges::find(resetting, form) != resetting.end()) return;
    resetting.push_back(form);
    if (fire(form, u"reset", true, true)) host.forms->reset(form);
    std::erase(resetting, form);
    dirty = true;
}

void PageScript::reset(Node* form) { impl_->resetForm(form); }

bool PageScript::auxClick(Node* target, float page_x, float page_y) {
    if (impl_->pointer.locked) target = impl_->pointer.locked;
    if (!target) return true;
    impl_->pointer_button = 1;
    const bool go_on = impl_->firePointer(target, u"auxclick", true, page_x, page_y, impl_->pointer.buttons, nullptr, true);
    impl_->pointer_button = 0;
    return go_on;
}

bool PageScript::selectionStarts(Node* target) {
    return !target || !impl_->connected(target) || impl_->fire(target, u"selectstart", true, true);
}

bool PageScript::contextMenu(Node* target, float page_x, float page_y) {
    if (impl_->pointer.locked) target = impl_->pointer.locked;
    if (!target) return true;
    impl_->pointer_button = 2;
    const bool go_on = impl_->firePointer(target, u"contextmenu", true, page_x, page_y, impl_->pointer.buttons, nullptr, true);
    impl_->pointer_button = 0;
    return go_on;
}

PageScript::WheelHeard PageScript::wheelHeard(const Node* target) const {
    Impl& s = *impl_;
    if (s.pointer.locked) target = s.pointer.locked;
    WheelHeard heard = WheelHeard::Nobody;
    const auto ask = [&](Object* o) {
        if (s.hasHandler(o, u"wheel")) heard = WheelHeard::MayKeep;   // (on the window it's passive, but seldom there)
        const Object* l = s.listenerList(o, false);
        if (!l) return;
        for (const Value& e : l->elements) {
            if (!e.isObject()) continue;
            const js::Property* type = e.asObject()->own(PropertyKey(u"type"));
            if (!type || !type->value.isString() || type->value.asString() != u"wheel") continue;
            const js::Property* passive = e.asObject()->own(PropertyKey(u"passive"));
            const bool told = passive && passive->value.isBoolean() && passive->value.asBoolean();
            heard = std::max(heard, told ? WheelHeard::Told : WheelHeard::MayKeep);
        }
    };
    for (const Node* n = target; n; n = [&] {
             const Node* in = assignedSlot(n);
             return in ? in : n->parent ? n->parent : n->shadow_host;
         }()) {
        // (A node no script has met has no listener, but may have an onwheel="".)
        if (const auto it = s.wrappers.find(n); it != s.wrappers.end()) ask(it->second);
        else if (n->attr("onwheel")) heard = WheelHeard::MayKeep;
    }
    ask(s.rt.global());
    if (const Impl::FrameScope* f = target ? s.frameHolding(target) : nullptr) ask(f->events);   // (its window, in a frame of this page's own)
    return heard;
}

bool PageScript::wheel(Node* target, float page_x, float page_y, float dx, float dy) {
    Impl& s = *impl_;
    if (s.pointer.locked) target = s.pointer.locked;
    if (!target) return true;
    const auto at = s.scrolledAt(target);
    const float sx = at.x, sy = at.y;
    return s.fire(target, u"wheel", true, true, [&](Object* e) {
        for (auto [k, v] : std::initializer_list<std::pair<const char16_t*, double>>{
                 {u"clientX", page_x - sx}, {u"clientY", page_y - sy}, {u"x", page_x - sx}, {u"y", page_y - sy}, {u"pageX", page_x}, {u"pageY", page_y},
                 {u"screenX", page_x - sx}, {u"screenY", page_y - sy}, {u"buttons", s.pointer.buttons}, {u"deltaX", dx}, {u"deltaY", dy}, {u"deltaMode", 0}})
            s.rt.put(e, k, Value::number(v), js::kEnumerable | js::kConfigurable);
        for (auto [k, bit] : std::initializer_list<std::pair<const char16_t*, uint32_t>>{{u"shiftKey", 1}, {u"ctrlKey", 2}, {u"altKey", 4}, {u"metaKey", 8}})
            s.rt.put(e, k, Value::boolean(s.pointer.modifiers & bit), js::kEnumerable | js::kConfigurable);
    });
}

void PageScript::pointerMoved(Node* target, Node* from, float page_x, float page_y) {
    Impl& s = *impl_;
    Impl::Pointer& p = s.pointer;
    s.pointer_button = -1;   // (none changed)
    struct Back { int& b; ~Back() { b = 0; } } back{s.pointer_button};
    if (target || p.buttons) {
        const auto at = s.scrolledAt(target);
        const float x = page_x - at.x, y = page_y - at.y;
        p.moved_x = p.placed ? x - p.x : 0;
        p.moved_y = p.placed ? y - p.y : 0;
        p.x = x;
        p.y = y;
        p.placed = true;
    } else {
        p.placed = false;   // gone out of the page: where it comes in isn't a move
    }
    s.settleCapture(page_x, page_y);
    // Told elsewhere than to what it's over: that hears of its coming when it's let go.
    Node* const aim = p.captured ? p.captured : !target && p.buttons ? s.doc.documentElement() : nullptr;
    if (aim) {
        if (!std::exchange(p.aside, true)) p.left = from;
        for (const char16_t* t : {u"pointermove", u"mousemove"})
            if (s.stillThere(aim) || aim == s.doc.documentElement()) s.firePointer(aim, t, true, page_x, page_y, p.buttons, nullptr, true);
        return;
    }
    if (std::exchange(p.aside, false)) {
        from = s.stillThere(p.left) ? p.left : nullptr;
        p.left = nullptr;
    }
    if (target != from) {
        const auto chain = [](Node* n) {
            std::vector<Node*> out;
            for (; n; n = n->parent ? n->parent : n->shadow_host)
                if (n->isElement()) out.push_back(n);
            return out;
        };
        const std::vector<Node*> left = chain(from), entered = chain(target);
        const auto in = [](const std::vector<Node*>& v, Node* n) { return std::find(v.begin(), v.end(), n) != v.end(); };
        if (from) {
            for (const char16_t* t : {u"pointerout", u"mouseout"}) s.firePointer(from, t, true, page_x, page_y, p.buttons, target, true);
            for (Node* n : left)
                if (!in(entered, n))
                    for (const char16_t* t : {u"pointerleave", u"mouseleave"}) s.firePointer(n, t, false, page_x, page_y, p.buttons, target, false);
        }
        if (target) {
            for (const char16_t* t : {u"pointerover", u"mouseover"}) s.firePointer(target, t, true, page_x, page_y, p.buttons, from, true);
            for (auto it = entered.rbegin(); it != entered.rend(); ++it)
                if (!in(left, *it))
                    for (const char16_t* t : {u"pointerenter", u"mouseenter"}) s.firePointer(*it, t, false, page_x, page_y, p.buttons, from, false);
        }
    }
    if (target)
        for (const char16_t* t : {u"pointermove", u"mousemove"}) s.firePointer(target, t, true, page_x, page_y, p.buttons, nullptr, true);
}

bool PageScript::pointerPressed(Node* target, bool down, float page_x, float page_y, int button) {
    if (down) impl_->user_acted = true;
    Impl& s = *impl_;
    Impl::Pointer& p = s.pointer;
    const int bit = button == 1 ? 4 : button == 2 ? 2 : 1;
    const bool held = p.buttons & bit;
    p.buttons = down ? p.buttons | bit : p.buttons & ~bit;
    const bool locked = p.locked != nullptr;
    if (locked) target = p.locked;
    s.settleCapture(page_x, page_y);
    // Let go outside the page: whoever heard of the press hears of this.
    if (!down && (p.captured || (!target && held))) target = p.captured ? p.captured : s.doc.documentElement();
    bool go_on = true;
    if (button == 0) {
        Impl::Presses& n = s.presses;
        if (const double now = s.now(); down) {
            const bool again = now - n.when < 500 && std::abs(page_x - n.x) < 5 && std::abs(page_y - n.y) < 5;
            n = {again ? n.count + 1 : 1, false, now, page_x, page_y};
        } else {
            n.let_go = true;
        }
    }
    if (target) {
        s.pointer_button = button;
        s.firePointer(target, down ? u"pointerdown" : u"pointerup", true, page_x, page_y, p.buttons, nullptr, true);
        go_on = s.firePointer(target, down ? u"mousedown" : u"mouseup", true, page_x, page_y, p.buttons, nullptr, true);
        s.pointer_button = 0;
    }
    if (!p.buttons) p.wanted = nullptr;
    s.settleCapture(page_x, page_y);
    if (locked) return false;   // (no text selected by it, nor anything focused)
    return go_on;
}

void PageScript::animationEvent(Node* target, const std::string& type, const std::string& name, float elapsed, int pseudo) {
    Impl& s = *impl_;
    s.fire(target, js::utf16(type), true, type.starts_with("transition"), [&](Object* e) {
        s.rt.put(e, type.starts_with("transition") ? u"propertyName" : u"animationName", str(name), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"elapsedTime", Value::number(elapsed), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"pseudoElement", str(pseudo == 1 ? "::before" : pseudo == 2 ? "::after" : ""), js::kEnumerable | js::kConfigurable);
    });
}

void PageScript::focusMoved(Node* from, Node* to) {
    Impl& s = *impl_;
    if (from == to) return;
    const auto tell = [&](Node* n, const char16_t* type, bool bubbles, Node* related) {
        s.fire(n, type, bubbles, false, [&](Object* e) { s.rt.put(e, u"relatedTarget", related ? s.wrap(related) : Value::null(), js::kEnumerable | js::kConfigurable); });
    };
    if (from && from == s.composing_in) composition(from, "compositionend", std::string(s.composing));
    s.composing_in = nullptr;
    if (from) {
        committed(from);
        tell(from, u"blur", false, to);
        tell(from, u"focusout", true, to);
    }
    if (to) {
        tell(to, u"focus", false, from);
        tell(to, u"focusin", true, from);
    }
}

Node* PageScript::Impl::refusedField(Node* form, std::string& why) {
    refused_ = false;
    try {
        const Value w = wrap(form), check = rt.get(w, u"[[refused fields]]");
        if (!check.isObject()) return nullptr;
        const Value got = rt.call(check, w, {});
        if (!got.isObject()) return nullptr;
        refused_ = true;
        why = js::utf8(rt.toStringValue(rt.get(got, u"why")));
        return node(rt.get(got, u"field"));
    } catch (const js::Thrown&) {   // (not to be told: it's sent, as it was before there were rules)
        refused_ = false;
        return nullptr;
    }
}

bool PageScript::Impl::mayGo(Node* form, Node* submitter) {
    if (asking_submit == form || asking_entries == form) return false;
    struct Asking {
        const Node*& now;
        const Node* was;
        ~Asking() { now = was; }
    } asking{asking_submit, std::exchange(asking_submit, form)};
    for (const Node* c : controlsOf(form))
        markAnswered(const_cast<Node*>(c));
    if (!form->attr("novalidate") && !(submitter && submitter->attr("formnovalidate"))) {
        std::string why;
        if (Node* field = refusedField(form, why)) {
            if (host.refused) host.refused(field, why);
            return false;
        }
        if (refused_) return false;
    }
    if (!fire(form, u"submit", true, true, [&](Object* e) { rt.put(e, u"submitter", wrap(submitter), js::kEnumerable | js::kConfigurable); })) return false;
    if (closesDialog(form, submitter)) return false;
    tellEntries(form, submitter);
    return true;
}

// A dialog's own OK and Cancel: the dialog closes, with the button's value as its answer.
bool PageScript::Impl::closesDialog(Node* form, Node* submitter) {
    const std::string* how = submitter ? submitter->attr("formmethod") : nullptr;
    if (!how) how = form->attr("method");
    if (!how || lower(*how) != "dialog") return false;
    Node* dialog = form->parent;
    while (dialog && !dialog->isHtml("dialog")) dialog = dialog->parent;
    if (!dialog || !dialog->attr("open")) return true;
    try {
        const std::string* answer = submitter ? submitter->attr("value") : nullptr;
        const Value arg[1] = {answer ? str(*answer) : Value::undefined()};
        rt.call(rt.get(Value::object(interface_protos["HTMLDialogElement"]), u"close"), wrap(dialog), std::span<const Value>(arg, 1));
    } catch (const js::Thrown&) {
    }
    return true;
}

// What it's to be sent with, if its page has a say in that: listeners of `formdata`, custom
// elements with a value of their own. Else what's in its fields, as when no script runs.
void PageScript::Impl::tellEntries(Node* form, Node* submitter) {
    FormState* const forms = host.forms;
    if (!forms) return;
    forms->told_form = nullptr;
    forms->told.clear();
    struct Asking {
        const Node*& now;
        const Node* was;
        ~Asking() { now = was; }
    } asking{asking_entries, std::exchange(asking_entries, form)};
    try {
        const Value w = wrap(form), ask = rt.get(w, u"[[told entries]]");
        if (!ask.isObject()) return;
        const Value arg[1] = {submitter ? wrap(submitter) : Value::null()};
        const Value got = rt.call(ask, w, std::span<const Value>(arg, 1));
        if (!got.isObject()) return;
        const auto at = [&](const Value& v, uint32_t i) { return rt.get(v, PropertyKey(Runtime::numberToString(i))); };
        const auto text = [&](const Value& v) { return js::utf8(rt.toStringValue(v)); };
        const auto count = [&](const Value& v) { return static_cast<uint32_t>(std::clamp(rt.toNumber(rt.get(v, u"length")), 0.0, 10000.0)); };
        std::vector<FormState::Entry> told;
        for (uint32_t i = 0; i < count(got); ++i) {
            const Value e = at(got, i);
            FormState::Entry entry{text(at(e, 0)), text(at(e, 1)), std::nullopt};
            if (count(e) == 5) {
                std::string bytes;
                (void)rt.bufferBytes(at(e, 4), bytes);
                entry.file = ChosenFile{entry.value, text(at(e, 2)), static_cast<int64_t>(rt.toIntegerOrInfinity(at(e, 3))), std::make_shared<const std::string>(std::move(bytes))};
            }
            told.push_back(std::move(entry));
        }
        forms->told = std::move(told);
        forms->told_form = form;
    } catch (const js::Thrown&) {   // (sent as its fields are)
    }
}
bool PageScript::submit(Node* form, Node* submitter) { return impl_->mayGo(form, submitter); }

std::string PageScript::copied(const Node* root) {
    Impl& s = *impl_;
    std::string out;
    if (root && root->type == NodeType::Document) s.task([&] {
        const Value how = s.rt.get(Value::object(s.rt.global()), u"__xwebCopied");
        if (!s.rt.isCallable(how)) return;
        const Value v = s.rt.call(how, Value::undefined(), std::vector<Value>{s.wrap(const_cast<Node*>(root))});
        if (v.isString()) out = js::utf8(s.rt.toStringValue(v));
    });
    return out;
}
std::optional<PageScript::Clip> PageScript::copying(Node* target, bool cut) {
    Impl& s = *impl_;
    if (!target || !s.connected(target)) return std::nullopt;
    Value held = Value::null();
    s.task([&] {
        const Value make = s.rt.get(Value::object(s.rt.global()), u"__xwebPasted");
        if (s.rt.isCallable(make)) held = s.rt.call(make, Value::undefined(), std::vector<Value>{});
    });
    if (s.fire(target, cut ? u"cut" : u"copy", true, true, [&](Object* e) { s.rt.put(e, u"clipboardData", held, js::kEnumerable | js::kConfigurable); })) return std::nullopt;
    Clip out;
    s.task([&] {
        const Value how = s.rt.get(Value::object(s.rt.global()), u"__xwebHeld");
        if (!s.rt.isCallable(how)) return;
        const Value both = s.rt.call(how, Value::undefined(), std::vector<Value>{held});
        out.text = js::utf8(s.rt.toStringValue(s.rt.get(both, u"text")));
        out.html = js::utf8(s.rt.toStringValue(s.rt.get(both, u"html")));
    });
    return out;
}
bool PageScript::pasting(Node* target, const std::string& text) {
    Impl& s = *impl_;
    if (!target || !s.connected(target)) return false;
    Value held = Value::null();
    s.task([&] {
        const Value make = s.rt.get(Value::object(s.rt.global()), u"__xwebPasted");
        if (s.rt.isCallable(make)) held = s.rt.call(make, Value::undefined(), std::vector<Value>{str(text)});
    });
    return s.fire(target, u"paste", true, true, [&](Object* e) { s.rt.put(e, u"clipboardData", held, js::kEnumerable | js::kConfigurable); }) && s.connected(target);
}
bool PageScript::edit(Node* host, const std::string& type, const std::string& data, size_t back, const std::string& html) {
    Impl& s = *impl_;
    if (!host || !s.connected(host)) return false;
    const bool pasted = type == "insertFromPaste";
    bool go_on = true;
    if (back) s.task([&] { s.callGlobal(u"__xwebEdit", {s.wrap(host), str("back"), Value::number(static_cast<double>(back))}); });
    std::string clean;
    if (pasted) {
        Value held = Value::null();
        if (!html.empty()) s.task([&] {
            const Value how = s.rt.get(Value::object(s.rt.global()), u"__xwebCleaned");
            if (s.rt.isCallable(how)) clean = js::utf8(s.rt.toStringValue(s.rt.call(how, Value::undefined(), std::vector<Value>{str(html)})));
        });
        s.task([&] {
            const Value make = s.rt.get(Value::object(s.rt.global()), u"__xwebPasted");
            if (s.rt.isCallable(make)) held = s.rt.call(make, Value::undefined(), std::vector<Value>{str(data), str(clean)});
        });
        go_on = s.fire(host, u"paste", true, true, [&](Object* e) { s.rt.put(e, u"clipboardData", held, js::kEnumerable | js::kConfigurable); });
        if (!go_on || !s.connected(host)) return false;
    }
    const auto about = [&](Object* e) {
        s.rt.put(e, u"inputType", str(type), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"data", type == "insertText" || pasted ? str(data) : Value::null(), js::kEnumerable | js::kConfigurable);
    };
    go_on = s.fire(host, u"beforeinput", true, true, about);
    if (!go_on || !s.connected(host) || !isEditable(host)) return false;
    bool done = false;
    s.task([&] {
        const Value how = s.rt.get(Value::object(s.rt.global()), u"__xwebEdit");
        if (s.rt.isCallable(how)) done = s.rt.toBoolean(s.rt.call(how, Value::undefined(), std::vector<Value>{s.wrap(host), str(type), str(data), str(clean)}));
    });
    if (done && s.connected(host)) s.fire(host, u"input", true, false, about);
    return done;
}

void PageScript::input(Node* control) {
    if (impl_->host.forms) impl_->host.forms->touch(control);
    impl_->fire(control, u"input", true, false);
}
void PageScript::selectionMoved() {
    if (const FormState* f = impl_->host.forms; f && f->focused) impl_->selectionMoved(f->focused);
}
void PageScript::change(Node* control) {
    if (impl_->host.forms) impl_->host.forms->touch(control);
    impl_->markAnswered(control);
    impl_->fire(control, u"change", true, false);
}
void PageScript::typed(Node* field, const std::string& was, const std::string& type, const std::string& data) {
    impl_->user_acted = true;
    Impl& s = *impl_;
    if (s.host.forms) s.host.forms->touch(field);
    if (s.typing.field != field) s.typing = {field, was};
    const bool composing = type == "insertCompositionText";
    const bool has_data = composing || type == "insertText" || type == "insertFromPaste";
    s.fire(field, u"input", true, false, [&](Object* e) {
        if (composing) s.rt.put(e, u"isComposing", Value::boolean(true), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"inputType", str(type), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"data", has_data ? str(data) : Value::null(), js::kEnumerable | js::kConfigurable);
    });
}
void PageScript::composition(Node* field, const std::string& type, const std::string& data) {
    impl_->user_acted = true;
    impl_->composing_in = type == "compositionend" ? nullptr : field;
    impl_->composing = data;
    impl_->fire(field, js::utf16(type), true, type != "compositionend", [&](Object* e) {
        impl_->rt.put(e, u"data", str(data), js::kEnumerable | js::kConfigurable);
    });
}
bool PageScript::composes(const Node* field) const { return field && impl_->composing_in == field; }
void PageScript::committed(Node* field) {
    Impl& s = *impl_;
    if (!field || s.typing.field != field) return;
    const std::string was = std::move(s.typing.was);
    s.typing = {};
    if (s.host.forms && s.connected(field) && s.host.forms->value(field) != was) change(field);
}

namespace {

// A key by where it is on the keyboard (evdev's number): event.code, event.keyCode, and
// event.key for one that types nothing.
struct KeyName {
    const char* code = nullptr;
    int key_code = 0;
    const char* key = nullptr;
};
KeyName keyName(int evdev) {
    static const std::unordered_map<int, KeyName> names = [] {
        std::unordered_map<int, KeyName> m = {
            {1, {"Escape", 27, "Escape"}}, {12, {"Minus", 189}}, {13, {"Equal", 187}}, {14, {"Backspace", 8, "Backspace"}}, {15, {"Tab", 9, "Tab"}},
            {26, {"BracketLeft", 219}}, {27, {"BracketRight", 221}}, {28, {"Enter", 13, "Enter"}}, {29, {"ControlLeft", 17, "Control"}},
            {39, {"Semicolon", 186}}, {40, {"Quote", 222}}, {41, {"Backquote", 192}}, {42, {"ShiftLeft", 16, "Shift"}}, {43, {"Backslash", 220}},
            {51, {"Comma", 188}}, {52, {"Period", 190}}, {53, {"Slash", 191}}, {54, {"ShiftRight", 16, "Shift"}}, {55, {"NumpadMultiply", 106}},
            {56, {"AltLeft", 18, "Alt"}}, {57, {"Space", 32, " "}}, {58, {"CapsLock", 20, "CapsLock"}}, {69, {"NumLock", 144, "NumLock"}},
            {70, {"ScrollLock", 145, "ScrollLock"}}, {71, {"Numpad7", 103}}, {72, {"Numpad8", 104}}, {73, {"Numpad9", 105}}, {74, {"NumpadSubtract", 109}},
            {75, {"Numpad4", 100}}, {76, {"Numpad5", 101}}, {77, {"Numpad6", 102}}, {78, {"NumpadAdd", 107}}, {79, {"Numpad1", 97}}, {80, {"Numpad2", 98}},
            {81, {"Numpad3", 99}}, {82, {"Numpad0", 96}}, {83, {"NumpadDecimal", 110}}, {86, {"IntlBackslash", 226}}, {87, {"F11", 122, "F11"}},
            {88, {"F12", 123, "F12"}}, {96, {"NumpadEnter", 13, "Enter"}}, {97, {"ControlRight", 17, "Control"}}, {98, {"NumpadDivide", 111}},
            {99, {"PrintScreen", 44, "PrintScreen"}}, {100, {"AltRight", 18, "Alt"}}, {102, {"Home", 36, "Home"}}, {103, {"ArrowUp", 38, "ArrowUp"}},
            {104, {"PageUp", 33, "PageUp"}}, {105, {"ArrowLeft", 37, "ArrowLeft"}}, {106, {"ArrowRight", 39, "ArrowRight"}}, {107, {"End", 35, "End"}},
            {108, {"ArrowDown", 40, "ArrowDown"}}, {109, {"PageDown", 34, "PageDown"}}, {110, {"Insert", 45, "Insert"}}, {111, {"Delete", 46, "Delete"}},
            {125, {"MetaLeft", 91, "Meta"}}, {126, {"MetaRight", 92, "Meta"}}, {127, {"ContextMenu", 93, "ContextMenu"}}};
        static const char* const digits[] = {"Digit1", "Digit2", "Digit3", "Digit4", "Digit5", "Digit6", "Digit7", "Digit8", "Digit9", "Digit0"};
        for (int i = 0; i < 10; ++i) m[2 + i] = {digits[i], i == 9 ? 48 : 49 + i};
        static const char* const letters[] = {"KeyA", "KeyB", "KeyC", "KeyD", "KeyE", "KeyF", "KeyG", "KeyH", "KeyI", "KeyJ", "KeyK", "KeyL", "KeyM",
                                              "KeyN", "KeyO", "KeyP", "KeyQ", "KeyR", "KeyS", "KeyT", "KeyU", "KeyV", "KeyW", "KeyX", "KeyY", "KeyZ"};
        const auto row = [&](int first, const char* keys) {
            for (; *keys; ++keys) m[first++] = {letters[*keys - 'A'], *keys};
        };
        row(16, "QWERTYUIOP");
        row(30, "ASDFGHJKL");
        row(44, "ZXCVBNM");
        static const char* const functions[] = {"F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10"};
        for (int i = 0; i < 10; ++i) m[59 + i] = {functions[i], 112 + i, functions[i]};
        return m;
    }();
    const auto it = names.find(evdev);
    return it != names.end() ? it->second : KeyName{};
}

}  // namespace

bool PageScript::key(Node* target, bool down, const std::string& given, int key_code, uint32_t modifiers, int evdev) {
    Impl& s = *impl_;
    if (!target) target = s.doc.body() ? s.doc.body() : s.doc.root();
    const KeyName name = keyName(evdev);
    std::string key = given;
    // The user's doing something in the page, but by Escape, a modifier alone, or a shortcut, which
    // may well be the browser's: Alt+D goes to its address field. (What one puts in a field, as
    // Ctrl+V does, is told as typed.)
    if (const std::string is = given == "Unidentified" && name.key ? name.key : given; down && !(modifiers & (2 | 4 | 8)))
        s.user_acted = s.user_acted || (is != "Escape" && is != "Shift" && is != "Control" && is != "Alt" && is != "AltGraph" && is != "Meta" && is != "CapsLock" && is != "Unidentified");
    bool repeat = false;
    if (evdev) {
        const auto held = s.keys_held.find(evdev);
        const double now = s.now();
        // Let go, it's the key it was when pressed, whatever it would type now (or nothing:
        // a game would go on walking).
        if (!down && held != s.keys_held.end()) key = held->second.first;
        else if (key == "Unidentified" && name.key) key = name.key;
        if (down) {
            // (Held for longer than a repeat takes, its letting go was missed.)
            repeat = held != s.keys_held.end() && now - held->second.second < 1500;
            s.keys_held[evdev] = {key, now};
        } else if (held != s.keys_held.end()) {
            s.keys_held.erase(held);
        }
    }
    const std::string code = name.code ? name.code : key.size() == 1 && std::isalpha(static_cast<unsigned char>(key[0])) ? "Key" + upper(key) : key;
    const int location = code.ends_with("Left") && !code.starts_with("A") && !code.starts_with("B") ? 1 : code.ends_with("Right") && !code.starts_with("A") && !code.starts_with("B") ? 2
                         : code == "AltLeft" ? 1 : code == "AltRight" ? 2 : code.starts_with("Numpad") ? 3 : 0;
    const bool go_on = s.fire(target, down ? u"keydown" : u"keyup", true, true, [&](Object* e) {
        s.rt.put(e, u"key", str(key), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"code", str(code), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"keyCode", Value::number(name.key_code ? name.key_code : key_code), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"which", Value::number(name.key_code ? name.key_code : key_code), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"location", Value::number(location), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"shiftKey", Value::boolean(modifiers & 1), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"ctrlKey", Value::boolean(modifiers & 2), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"altKey", Value::boolean(modifiers & 4), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"metaKey", Value::boolean(modifiers & 8), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"repeat", Value::boolean(repeat), js::kEnumerable | js::kConfigurable);
    });
    // A key that types something: keypress too, with the character (what many a page's "Enter
    // searches" listens for). Not a Korean letter: those are put together first.
    if (!down || !go_on || (modifiers & (2u | 4u | 8u)) || !s.connected(target)) return go_on;
    const std::u16string typed = js::utf16(key);
    const int ch = key == "Enter" ? 13 : typed.size() == 1 && !(typed[0] >= 0x1100 && typed[0] < 0x1200) && !(typed[0] >= 0x3130 && typed[0] < 0x3190) && !(typed[0] >= 0xAC00 && typed[0] < 0xD7A4) ? typed[0] : 0;
    if (!ch) return go_on;
    return s.fire(target, u"keypress", true, true, [&](Object* e) {
        s.rt.put(e, u"key", str(key), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"code", str(code), js::kEnumerable | js::kConfigurable);
        for (const char16_t* k : {u"keyCode", u"charCode", u"which"}) s.rt.put(e, k, Value::number(ch), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"location", Value::number(location), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"shiftKey", Value::boolean(modifiers & 1), js::kEnumerable | js::kConfigurable);
        s.rt.put(e, u"repeat", Value::boolean(repeat), js::kEnumerable | js::kConfigurable);
    });
}

// Somewhere else on the same page (a link to "#there", location.hash): its address, and
// the page told, as a task of its own.
void PageScript::Impl::fragmentChanged(const std::string& url, bool replace) {
    const std::string from = std::exchange(host.url, url);
    if (from == url) return;
    if (!replace) {
        addHistory(Value::null());
    } else if (history_object) {
        history_object->slots[0] = history_object->slots[1 + history_at] = Value::null();
        history_urls[history_at] = url;
    }
    laterTask([this, from, url] {
        firePopState();
        fireHashChange(from, url);
    });
}
void PageScript::Impl::laterTask(std::function<void()> what) {
    if (tasks.size() >= kMaxTimers) return;
    tasks.push_back({Value::object(rt.newFunction(u"", 0, [what = std::move(what)](Runtime&, const Value&, Args) {
                         what();
                         return Value::undefined();
                     })),
                     now()});
}
void PageScript::Impl::selectionMoved(const Node* field) {
    if (!host.forms || !isTypedInto(controlKind(field))) return;
    const auto now = host.forms->selection(field);
    if (!now) return;
    FormState::Selection& told = told_selections[field];   // (at first, its start)
    if (told.anchor == now->anchor && told.caret == now->caret) return;
    told = *now;
    if (std::find(selection_news.begin(), selection_news.end(), field) != selection_news.end()) return;
    selection_news.push_back(field);
    if (selection_news.size() > 1) return;   // (its task is there already)
    laterTask([this] {
        for (const Node* n : std::exchange(selection_news, {})) {
            const auto s = host.forms ? host.forms->selection(n) : std::nullopt;
            if (s && s->anchor != s->caret) fire(const_cast<Node*>(n), u"select", true, false);
            fire(const_cast<Node*>(n), u"selectionchange", true, false);
        }
    });
}
std::optional<PageScript::Host::PageSelection> PageScript::Impl::pageSelection(const Node* root) const {
    auto s = host.page_selection ? host.page_selection() : std::nullopt;
    if (s && !(s->anchor && s->focus && rootOf(s->anchor) == rootOf(s->focus) && (!root || rootOf(s->anchor) == root))) s.reset();
    return s;
}
void PageScript::boxScrolled(const Node* box) {
    Impl& s = *impl_;
    if (std::ranges::find(s.scrolled_boxes, box) != s.scrolled_boxes.end()) return;   // (however far by then: once)
    s.scrolled_boxes.push_back(box);
    if (s.scrolled_boxes.size() > 1) return;
    s.laterTask([&s] {
        for (const Node* n : std::exchange(s.scrolled_boxes, {}))
            if (s.connected(n)) {
                // (A page's root, scrolled in its frame: its document hears of it, and the window.)
                const bool page = n->parent && n->parent->type == NodeType::Document;
                s.fire(const_cast<Node*>(page ? n->parent : n), u"scroll", page, false);
                s.scrolls(page ? n->parent : n);
            }
    });
}
void PageScript::pageSelectionMoved() {
    Impl& s = *impl_;
    if (std::exchange(s.page_selection_news, true)) return;
    s.laterTask([&s] {
        s.page_selection_news = false;
        auto now = s.pageSelection();
        const auto places = [](const auto& p) { return p ? std::tuple(p->anchor, p->anchor_at, p->focus, p->focus_at) : std::tuple<const Node*, size_t, const Node*, size_t>{}; };
        if (places(now) == places(s.told_page_selection)) return;
        // The document it's in, and the one it was in, if that's another (and still there).
        Node* const root = const_cast<Node*>(now ? Impl::rootOf(now->anchor) : nullptr);
        Node* const was = const_cast<Node*>(std::exchange(s.told_page_root, root));
        s.told_page_selection = std::move(now);
        for (Node* n : {was == root ? nullptr : was, root})
            if (n && (n == s.doc.root() || s.frameHolding(n))) s.fire(n, u"selectionchange", false, false);
    });
}
void PageScript::Impl::firePopState() {
    fire(nullptr, u"popstate", false, false, [&](Object* e) {
        rt.put(e, u"state", history_object ? history_object->slots[0] : Value::null(), js::kEnumerable | js::kConfigurable);
    });
}
void PageScript::Impl::fireHashChange(const std::string& from, const std::string& to) {
    fire(nullptr, u"hashchange", false, false, [&](Object* e) {
        rt.put(e, u"oldURL", str(from), js::kEnumerable | js::kConfigurable);
        rt.put(e, u"newURL", str(to), js::kEnumerable | js::kConfigurable);
    });
}
// A new place after this one: those that were after it are gone.
void PageScript::Impl::addHistory(const Value& state) {
    history_urls.resize(++history_at);
    history_urls.push_back(host.url);
    history_length = host.history_before + history_at + 1;
    if (!history_object) return;
    std::vector<Value>& slots = history_object->slots;
    slots.resize(1 + history_at);
    slots.push_back(state);
    slots[0] = state;
    if (history_at > kMaxHistory) slots[history_at - kMaxHistory] = Value::null();
}
bool PageScript::Impl::traversed(size_t entry) {
    if (!history_object || entry >= history_urls.size()) return true;
    const std::string from = std::exchange(host.url, history_urls[entry]);
    history_at = entry;
    history_object->slots[0] = history_object->slots[1 + entry];
    const std::string to = host.url;
    firePopState();
    if (from != to && parseUrl(from).withoutFragment() == parseUrl(to).withoutFragment()) fireHashChange(from, to);
    return js::utf8(rt.toStringValue(rt.get(Value::object(history_object), u"scrollRestoration"))) != "manual";
}
std::optional<std::string> PageScript::Impl::blobText(const std::string& url) {
    if (!rt.isCallable(blob_lookup)) return std::nullopt;
    const Value url_value = Value::string(js::utf16(url));
    const Value got = rt.call(blob_lookup, Value::undefined(), std::span<const Value>(&url_value, 1));
    std::string text;
    if (!got.isObject() || !rt.bufferBytes(rt.get(got, PropertyKey(u"0")), text)) return std::nullopt;
    return text;
}
size_t PageScript::fragmentChanged(const std::string& url) {
    impl_->fragmentChanged(url, false);
    return impl_->history_at;
}
bool PageScript::traversed(size_t entry) {
    bool scroll_back = true;
    impl_->task([&] { scroll_back = impl_->traversed(entry); });
    impl_->drainMicrotasks();
    return scroll_back;
}

// A script going somewhere: on this page, or to another.
void PageScript::Impl::goTo(const std::string& url, bool replace) {
    const Url to = parseUrl(url);
    if (!to.has_fragment || to.withoutFragment() != parseUrl(host.url).withoutFragment()) {
        if (host.navigate_instead && (replace || ready_state != "complete")) host.navigate_instead(url, replace);
        else if (host.navigate) host.navigate(url);
        return;
    }
    const bool other = url != host.url;
    fragmentChanged(url, replace);
    if (other && host.address_changed) host.address_changed(url, !replace, history_at);
    if (host.to_fragment) host.to_fragment(to.fragment);
}

void PageScript::setHidden(bool hidden) {
    Impl& s = *impl_;
    if (s.hidden == hidden) return;
    s.hidden = hidden;
    s.hidden_timers_at = s.now() + 1000;
    s.task([&] { s.fire(s.doc.root(), u"visibilitychange", true, false); });
    s.drainMicrotasks();
}

void PageScript::fullScreenChanged(bool on) {
    Impl& s = *impl_;
    s.task([&] { s.callGlobal(u"__xwebFullChanged", {Value::boolean(on)}); });
    s.drainMicrotasks();
}

void PageScript::pointerLockChanged(bool on) {
    Impl& s = *impl_;
    s.task([&] { s.callGlobal(u"__xwebLockChanged", {Value::boolean(on)}); });
    s.drainMicrotasks();
}

void PageScript::pointerMotion(float dx, float dy) {
    Impl& s = *impl_;
    Impl::Pointer& p = s.pointer;
    if (!s.stillThere(p.locked)) return;
    p.moved_x = dx;
    p.moved_y = dy;
    const auto at = s.scrolledAt(p.locked);
    const float page_x = p.x + at.x, page_y = p.y + at.y;
    s.pointer_button = -1;
    for (const char16_t* t : {u"pointermove", u"mousemove"})
        if (s.stillThere(p.locked)) s.firePointer(p.locked, t, true, page_x, page_y, p.buttons, nullptr, true);
    s.pointer_button = 0;
}

void PageScript::frameFullScreen(Node* iframe) {
    Impl& s = *impl_;
    s.task([&] { s.callGlobal(u"__xwebFullFrame", {s.wrap(iframe)}); });
    s.drainMicrotasks();
}

void PageScript::resized(float w, float h) {
    Impl& s = *impl_;
    if (s.host.viewport_w == w && s.host.viewport_h == h) return;
    s.host.viewport_w = w;
    s.host.viewport_h = h;
    s.task([&] {
        s.fire(nullptr, u"resize", false, false);
        s.callGlobal(u"__xwebMediaChanged", {});   // (matchMedia's lists: those now otherwise)
    });
    s.drainMicrotasks();
}

bool PageScript::mayAskBeforeLeaving() const {
    Impl& s = *impl_;
    if (!s.user_acted) return false;
    if (s.hears_leaving) return true;
    // (A body's onbeforeunload="..." is its window's.)
    const auto hears = [&](Object* window) {
        if (s.hasHandler(window, u"beforeunload")) return true;
        const Node* body = s.bodyOfWindow(window);
        return body && body->attr("onbeforeunload");
    };
    if (hears(s.rt.global())) return true;
    for (const auto& [n, f] : s.frame_scopes)
        if (f.events && f.iframe && s.connected(f.iframe) && hears(f.events)) return true;
    return false;
}

bool PageScript::asksBeforeLeaving() {
    Impl& s = *impl_;
    if (s.leaving) return false;   // (asked from inside: a handler that goes elsewhere itself)
    std::vector<Object*> windows{s.rt.global()};
    for (const auto& [n, f] : s.frame_scopes)
        if (f.events && f.events != s.rt.global() && f.iframe && s.connected(f.iframe)) windows.push_back(f.events);
    bool asks = false;
    for (Object* w : windows) {
        const auto was = s.frame_scopes.size();
        Object* e = s.makeEvent(u"beforeunload", false, true);
        if (const auto it = s.event_protos.find(u"BeforeUnloadEvent"); it != s.event_protos.end()) e->prototype = it->second;
        s.rt.put(e, u"returnValue", Value::string(u""), js::kDefaultFlags);
        std::vector<Value> held{Value::object(e)};
        for (Object* o : windows) held.push_back(Value::object(o));
        s.rt.temp_lists.push_back(&held);
        s.leaving = e;
        bool kept = false;
        s.task([&] {
            kept = !s.dispatch(w, e);
            kept = !s.rt.toStringValue(s.rt.get(Value::object(e), u"returnValue")).empty() || kept;
        });
        s.leaving = nullptr;
        s.rt.temp_lists.pop_back();
        asks = asks || kept;
        if (s.frame_scopes.size() != was) break;   // (frames came or went: the ones after may be gone)
    }
    return asks && s.user_acted;
}

void PageScript::imageLoaded(const std::string& url, bool ok) {
    Impl& s = *impl_;
    if (s.imgs_by_source_changes != s.dirty.changes || s.imgs_by_source_w != s.host.viewport_w || s.imgs_by_source_h != s.host.viewport_h ||
        s.imgs_by_source_base != s.host.base) {
        s.imgs_by_source.clear();
        std::vector<Node*> todo{s.doc.root()};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (n->isHtml("img"))
                if (const auto src = imageSourceOf(n, {s.host.viewport_w, s.host.viewport_h}))
                    s.imgs_by_source[resolveUrl(s.host.base, *src)].push_back(n);
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
            if (n->shadow_root) todo.push_back(n->shadow_root);
        }
        s.imgs_by_source_changes = s.dirty.changes;
        s.imgs_by_source_w = s.host.viewport_w;
        s.imgs_by_source_h = s.host.viewport_h;
        s.imgs_by_source_base = s.host.base;
    }
    std::vector<Node*> imgs;
    if (const auto found = s.imgs_by_source.find(url); found != s.imgs_by_source.end()) imgs = found->second;
    for (Node* n : s.script_images)
        if (std::find(imgs.begin(), imgs.end(), n) == imgs.end())
            if (const auto src = imageSourceOf(n, {s.host.viewport_w, s.host.viewport_h}); src && resolveUrl(s.host.base, *src) == url) imgs.push_back(n);
    // Each once for this source; a script's own ones are then done with (until it sets another).
    std::erase_if(imgs, [&](Node* n) {
        auto [it, fresh] = s.image_fired.try_emplace(n, url);
        if (fresh || it->second != url) {
            it->second = url;
            return false;
        }
        return true;
    });
    std::erase_if(s.script_images, [&](Node* n) { return std::find(imgs.begin(), imgs.end(), n) != imgs.end(); });
    for (Node* n : imgs) s.fire(n, ok ? u"load" : u"error", false, false);
    s.drainMicrotasks();
}

void PageScript::sheetLoaded(const std::string& url, bool ok) {
    Impl& s = *impl_;
    std::vector<Node*> links, todo{s.doc.root()};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (n->isHtml("link"))
            if (const std::string* href = n->attr("href"); href && resolveUrl(s.host.base, *href) == url) {
                const std::string rel = n->attr("rel") ? lower(*n->attr("rel")) : std::string{};
                const std::string as = n->attr("as") ? lower(*n->attr("as")) : std::string{};
                if (rel.find("stylesheet") != std::string::npos || (rel.find("preload") != std::string::npos && as == "style")) links.push_back(n);
            }
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
    }
    // (Each once: not again from a cache's queue.)
    std::erase_if(s.sheet_events, [&](const auto& e) { return std::find(links.begin(), links.end(), e.first) != links.end(); });
    for (Node* n : links) s.fire(n, ok ? u"load" : u"error", false, false);
    s.drainMicrotasks();
}

void PageScript::toggle(Node* details) {
    Impl& s = *impl_;
    if (!details) return;
    if (details->attr("open")) s.removeAttr(details, "open");
    else s.setAttr(details, "open", "");
    // (As a task, as when a script opens it: afterAttr.)
    s.fireToggles();
}

void PageScript::mediaEvent(Node* media, const std::string& type) {
    Impl& s = *impl_;
    if (!media) return;
    const Value hook = s.rt.get(Value::object(s.rt.global()), u"__xwebMediaEvent");
    if (!s.rt.isCallable(hook)) return;
    s.task([&] {
        const Value args[2] = {s.wrap(media), str(type)};
        s.rt.call(hook, Value::undefined(), std::span<const Value>(args, 2));
    });
    s.drainMicrotasks();
}

void PageScript::cameraSays(const std::string& what, uint32_t width, uint32_t height) {
    Impl& s = *impl_;
    const Value hook = s.rt.get(Value::object(s.rt.global()), u"__xwebCameraSays");
    if (!s.rt.isCallable(hook)) return;
    s.task([&] {
        const Value args[3] = {str(what), Value::number(width), Value::number(height)};
        s.rt.call(hook, Value::undefined(), std::span<const Value>(args, 3));
    });
    s.drainMicrotasks();
}

void PageScript::scrolled() {
    Impl& s = *impl_;
    s.fire(s.doc.root(), u"scroll", true, false);   // (at the document, and up to the window)
    s.scrolls(s.doc.root());
}

// It has scrolled: once it hasn't for a tenth of a second, it has come to rest.
constexpr double kScrollRest = 100;
void PageScript::Impl::scrolls(const Node* n) {
    const auto it = std::ranges::find(scrolling, n, &std::pair<const Node*, double>::first);
    if (it != scrolling.end()) it->second = now();
    else scrolling.emplace_back(n, now());
    scrollRest();
}
void PageScript::Impl::scrollRest() {
    if (scrolling.empty() || timers.size() >= kMaxTimers) return;
    // (Still there? A page may clear every timer there is.)
    if (scroll_rest && std::ranges::any_of(timers, [&](const Timer& t) { return t.id == scroll_rest; })) return;
    scroll_rest = next_timer;
    const double first = std::ranges::min_element(scrolling, {}, &std::pair<const Node*, double>::second)->second;
    timers.push_back({next_timer++, first + kScrollRest, kScrollRest, false, Value::object(rt.newFunction(u"", 0, [this](Runtime&, const Value&, Args) {
                          scroll_rest = 0;
                          std::vector<const Node*> rests;
                          std::erase_if(scrolling, [&](const auto& e) {
                              if (now() < e.second + kScrollRest) return false;
                              rests.push_back(e.first);
                              return true;
                          });
                          for (const Node* n : rests)
                              if (connected(n)) fire(const_cast<Node*>(n), u"scrollend", n->type == NodeType::Document, false);
                          scrollRest();
                          return Value::undefined();
                      })), {}, 0});
}

bool PageScript::laidOut() {
    Impl& s = *impl_;
    if (!s.observing || !s.rt.isCallable(s.look_again)) return false;
    if (!std::exchange(s.looking, true)) s.tasks.push_back({s.look_again, s.now()});
    return true;
}

std::shared_ptr<MediaSourceStreams> PageScript::mediaSourceOf(const Node* element) const {
    const auto it = impl_->media_source_elements.find(element);
    return it == impl_->media_source_elements.end() ? nullptr : it->second;
}

std::vector<MediaKey> PageScript::mediaKeysOf(const Node* element) const {
    const auto it = impl_->media_keys.find(element);
    return it == impl_->media_keys.end() ? std::vector<MediaKey>{} : it->second;
}

std::shared_ptr<MediaSourceStreams> PageScript::mediaSource(const std::string& url) const {
    const auto it = impl_->media_source_urls.find(url);
    return it == impl_->media_source_urls.end() ? nullptr : it->second;
}

std::optional<double> PageScript::dueIn() const {
    const Impl& s = *impl_;
    if (!s.tasks.empty() || !s.sheet_events.empty() || !s.toggled.empty() || s.inbox->count.load() > 0) return 0;
    std::optional<double> in;
    const double now = impl_->now();
    for (const Impl::Timer& t : s.timers) in = std::min(in.value_or(1e9), std::max(t.due, s.hidden ? s.hidden_timers_at : 0.0) - now);
    if (!s.frames.empty() && !s.hidden) in = std::min(in.value_or(1e9), s.last_frames + 16 - now);
    if (!s.idles.empty()) in = std::min(in.value_or(1e9), 2.0);
    if (s.load_waits) in = std::min(in.value_or(1e9), s.load_images.empty() && s.load_scripts.empty() ? 0.0 : s.load_by - now);
    // XWEB_PROBE's time (see tick), on a page with nothing else to do.
    static const bool probing = std::getenv("XWEB_PROBE") != nullptr;
    if (probing && !s.probe_done) in = std::min(in.value_or(1e9), s.probe_at == 0 ? 0.0 : s.probe_at - now);
    if (in) in = std::max(0.0, *in);
    return in;
}

std::optional<double> PageScript::rest(double quiet_ms) {
    // What the last collection left to free, a few ms at a time.
    if (impl_->rt.freeDead(20'000) > 0) return 5;
    // A collection holds the page up (some 50 ms for a news page's), so only while nobody's
    // using it, and once it has loaded.
    constexpr double kQuiet = 2000, kAfterLoad = 3000, kOften = 5000, kSeldom = 120'000;
    // Not until the heap has grown by half what was live (100,000 cells at least): a
    // collection costs by what's live, not by what it frees (YouTube's, 600,000 live,
    // took 230 ms each 5 s to free a fifth, while its video played).
    constexpr size_t kGrowth = 100'000;
    static const bool never = std::getenv("XWEB_NO_REST") != nullptr;   // (for comparing)
    Impl& s = *impl_;
    const size_t live = s.rt.liveAfterGc();
    if (never || s.parsing || s.load_waits || (s.rt.heapSize() < live + std::max(kGrowth, live / 2) && s.rt.externalSinceGc() < js::Runtime::kExternalGrowth / 4)) return std::nullopt;
    const double now = s.now();
    if (s.rest_at < 0) s.rest_at = now + kAfterLoad;
    if (const double wait = std::max(s.rest_at - now, kQuiet - quiet_ms); wait > 0) return wait;
    const size_t before = s.rt.heapSize();
    s.rt.collectGarbage(/*now=*/false);
    s.rest_every = before - s.rt.liveAfterGc() < before / 8 ? std::min(s.rest_every * 2, kSeldom) : kOften;
    s.rest_at = s.now() + s.rest_every;
    if (s.rt.freeDead(20'000) > 0) return 5;
    return std::nullopt;
}

bool PageScript::framesDue() const { return !impl_->hidden && !impl_->frames.empty() && impl_->now() - impl_->last_frames >= 15; }

// One of what waits for the page to be idle, at a tick's end: when nothing else is due and the
// tick itself was short (its drawing comes first); or one that has waited as long as it may.
// (Run as timers of 1 ms, youtube.com's work for later went before its title and its list.)
void PageScript::Impl::runIdle(double began) {
    // (A page that's never idle, an animation of ours too slow for it, isn't kept from it for good.)
    constexpr double kLongest = 5000, kShort = 8, kMost = 50, kLeast = 3;
    if (idles.empty()) return;
    const double t = now();
    auto it = std::min_element(idles.begin(), idles.end(), [](const Idle& a, const Idle& b) { return a.by < b.by; });
    const bool late = it->by <= t;
    double room = kMost;
    if (!late) {
        it = idles.begin();
        if (t - it->asked < kLongest) {
            if (!tasks.empty() || !sheet_events.empty() || t - began > kShort) return;
            for (const Timer& x : timers) room = std::min(room, x.due - t);
            if (!frames.empty() && !hidden) room = std::min(room, last_frames + 16 - t);
            if (room < kLeast) return;
        }
    }
    const Value fn = it->fn;
    idles.erase(it);
    const Value given[] = {Value::boolean(late), Value::number(late ? 0 : room)};
    task([&] { rt.call(fn, Value::undefined(), given); });
    drainMicrotasks();
}

void PageScript::tick(bool draw) {
    Impl& s = *impl_;
    const double now = s.now();
    // XWEB_PROBE=<expression>: for finding what a page is up to, its value 15 seconds on
    // (XWEB_PROBE_MS: so many milliseconds) as a "probe:" line on stderr. Worked out here,
    // not by a page timer: pages clear every timer, never get to load, or quiet the console.
    static const char* probe = std::getenv("XWEB_PROBE");
    if (probe && !s.probe_done) {
        if (s.probe_at == 0) s.probe_at = now + std::atof(std::getenv("XWEB_PROBE_MS") ? std::getenv("XWEB_PROBE_MS") : "15000");
        else if (now >= s.probe_at) {
            s.probe_done = true;
            s.rt.method(s.rt.global(), u"__xwebProbe", 1, [](Runtime& rt, const Value&, Args a) {
                std::fprintf(stderr, "[page log] probe: %s\n", js::utf8(*rt.toString(arg(a, 0))).c_str());
                return Value::undefined();
            });
            std::string text;
            try {
                const auto r = s.rt.evaluate(probe, "probe", true);
                text = r.ok ? "probe: " + js::utf8(*s.rt.toString(r.value)) : "probe threw: " + r.error + r.where;
            } catch (...) {
                text = "probe threw";
            }
            std::fprintf(stderr, "[page log] probe: %s\n", text.c_str());
        }
    }
    // What's on the full screen was taken out of the page.
    if (!s.full.empty() && !s.inDocument(s.full.front())) s.task([&] { s.callGlobal(u"__xwebFullGone", {}); });
    if (s.pointer.locked && !s.inDocument(s.pointer.locked)) s.task([&] { s.callGlobal(u"__xwebLockGone", {}); });
    // XWEB_DEBUG_PERF: a timer or frame callback that held the page up, by its name and text.
    // (When it ended: by the page clock, and by the system one, "mono", to line it up
    // with an outside profiler's samples.)
    static const bool perf = std::getenv("XWEB_DEBUG_PERF") != nullptr;
    const auto timed = [&](const char* what, const Value& fn, auto&& run) {
        const double t0 = perf ? s.now() : 0;
        run();
        if (!perf) return;
        // (XWEB_DEBUG_PERF_MS=n: those that took n ms or more, not 50.)
        static const double slow = std::getenv("XWEB_DEBUG_PERF_MS") ? std::strtod(std::getenv("XWEB_DEBUG_PERF_MS"), nullptr) : 50;
        if (const double ms = s.now() - t0; ms >= slow) {
            std::string text;
            try {
                const Value proto = s.rt.get(s.rt.get(Value::object(s.rt.global()), u"Function"), u"prototype");
                text = js::utf8(*s.rt.toString(s.rt.call(s.rt.get(proto, u"toString"), fn, {})));
            } catch (...) {
            }
            for (char& c : text)
                if (c == '\n') c = ' ';
            std::fprintf(stderr, "[perf] %s %.0f ms (ends at %.0f, mono %.0f): %s\n", what, ms, s.now(), std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(), text.substr(0, 200).c_str());
        }
    };
    s.drainInbox();   // (workers' messages, and their answers)
    s.fireToggles();
    if (!s.sheet_events.empty()) {
        std::vector<std::pair<Node*, bool>> events;
        events.swap(s.sheet_events);
        for (const auto& [n, ok] : events) s.fire(n, ok ? u"load" : u"error", false, false);
        s.drainMicrotasks();
    }
    // Tasks and due timers by when each was to run: timers that fell due while something
    // else ran go before a task posted since. (By turns, a page's eight countdown timers
    // each had React draw all of it again by itself, a message after each: 11st.co.kr's
    // kept a core busy for good, where all eight then one drawing do.) For so long a tick,
    // so the page can't starve the window. (Hidden: its timers once a second at most.)
    const bool timers_wait = s.hidden && now < s.hidden_timers_at;
    if (s.hidden && !timers_wait) s.hidden_timers_at = now + 1000;
    for (int ran = 0; ran < 5000 && (ran == 0 || s.now() - now < 30); ++ran) {
        if (s.rt.on_breathe) s.rt.on_breathe();   // (its steps are counted a task: many short ones came to no breath)
        const double at = s.now();
        auto it = std::min_element(s.timers.begin(), s.timers.end(), [](const Impl::Timer& a, const Impl::Timer& b) {
            return a.due < b.due || (a.due == b.due && a.id < b.id);
        });
        const bool timer_due = !timers_wait && it != s.timers.end() && it->due <= at;
        if (!s.tasks.empty() && (!timer_due || s.tasks.front().at < it->due)) {
            const Value fn = s.tasks.front().fn;
            s.tasks.pop_front();
            s.timer_level = 0;
            timed("task", fn, [&] { s.task([&] { s.rt.call(fn, Value::undefined(), {}); }); });
            s.drainMicrotasks();
            continue;
        }
        if (!timer_due) break;
        Impl::Timer t = *it;
        if (t.repeat) it->due = at + t.interval;
        else s.timers.erase(it);
        s.timer_level = t.level;
        timed("timer", t.fn, [&] { s.task([&] { s.rt.call(t.fn, Value::object(s.rt.global()), t.args); }); });
        s.timer_level = 0;
        s.drainMicrotasks();
    }
    if (s.load_waits) {
        std::erase_if(s.load_images, [&](const std::string& url) { return !s.host.image_pending(url); });
        if ((s.load_images.empty() && s.load_scripts.empty()) || s.now() >= s.load_by) {
            s.sayLoaded();
            s.drainMicrotasks();
        }
    }
    if (!s.frames.empty() && draw && !s.hidden) {
        s.last_frames = s.now();
        s.running_frames.clear();
        s.running_frames.swap(s.frames);
        const Value stamp = Value::number(s.now());
        for (size_t i = 0; i < s.running_frames.size(); ++i) {
            const Value fn = s.running_frames[i].second;
            if (!s.rt.isCallable(fn)) continue;   // cancelled during this round
            if (s.rt.on_breathe) s.rt.on_breathe();
            timed("frame", fn, [&] { s.task([&] { s.rt.call(fn, Value::undefined(), std::span<const Value>(&stamp, 1)); }); });
        }
        s.running_frames.clear();
        s.drainMicrotasks();
    }
    s.runIdle(now);
    s.collect();
}

bool PageScript::waitingForScript() const { return !impl_->waiting_for.empty(); }

bool PageScript::busy() const {
    static const bool probing = std::getenv("XWEB_PROBE") != nullptr;
    return !impl_->timers.empty() || !impl_->tasks.empty() || !impl_->idles.empty() || !impl_->frames.empty() || impl_->load_waits || !impl_->sheet_events.empty() || !impl_->toggled.empty() || impl_->inbox->count.load() > 0 ||
           (probing && !impl_->probe_done);
}

bool PageScript::dirty() const { return impl_->dirty; }

const std::vector<const Node*>* PageScript::onlyStyleAttributes() const {
    return impl_->dirty.other || impl_->dirty.sheets || !impl_->dirty.attributes.empty() ? nullptr : &impl_->dirty.style_attributes;
}

bool PageScript::blobBytes(const std::string& url, std::string& bytes, std::string& type) {
    Impl& s = *impl_;
    if (!s.rt.isCallable(s.blob_lookup)) return false;
    const Value url_value = Value::string(js::utf16(url));
    const Value got = s.rt.call(s.blob_lookup, Value::undefined(), std::span<const Value>(&url_value, 1));
    if (!got.isObject()) return false;
    const Value data = s.rt.get(got, PropertyKey(u"0"));
    type = js::utf8(s.rt.toStringValue(s.rt.get(got, PropertyKey(u"1"))));
    return s.rt.bufferBytes(data, bytes);
}

Node* PageScript::frameDocument(const Node* iframe, uint64_t* changes) const {
    for (const auto& [d, f] : impl_->frame_scopes)
        if (f.iframe == iframe && f.changes) {
            if (changes) *changes = f.changes;
            return const_cast<Node*>(d);
        }
    return nullptr;
}

uint64_t PageScript::frameChanges() const { return impl_->frame_changes; }
bool PageScript::inFrame(const Node* n) const { return impl_->frameHolding(n) != nullptr; }

bool PageScript::takeCanvasDrawn() { return std::exchange(impl_->canvas_drawn, false); }

bool PageScript::sameSheets() const { return !impl_->dirty.other && !impl_->dirty.sheets; }

bool PageScript::changedElements() const {
    const auto& d = impl_->dirty;
    return d.other || d.sheets || !d.style_attributes.empty() || !d.attributes.empty();
}

const std::vector<const Node*>* PageScript::onlyChangedIn() const {
    return impl_->dirty.other || impl_->dirty.sheets || !impl_->dirty.style_attributes.empty() ? nullptr : &impl_->dirty.attributes;
}

bool PageScript::takeChanges(std::vector<const Node*>& style_attributes, std::vector<const Node*>& attributes, bool* sheets) {
    Impl& s = *impl_;
    for (Node* n : std::exchange(s.taken_out, {})) s.left_over.try_emplace(n, false);
    const bool other = std::exchange(s.dirty.other, false);
    const bool sheets_changed = std::exchange(s.dirty.sheets, false);
    if (sheets) *sheets = sheets_changed;
    else if (sheets_changed) return true;   // (as anything else, to one that can't tell)
    style_attributes = std::exchange(s.dirty.style_attributes, {});
    attributes = std::exchange(s.dirty.attributes, {});
    return other;
}

bool PageScript::takeDirty() {
    const bool d = impl_->dirty;
    impl_->dirty = false;
    return d;
}

}  // namespace fbx::xweb
