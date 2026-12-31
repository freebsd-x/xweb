#include "xweb/dom.h"

#include <sys/mman.h>

#include <algorithm>
#include <new>
#include <utility>

namespace fbx::xweb {

const std::string* Node::attr(std::string_view attr_name) const noexcept {
    for (const auto& a : attrs)
        if (a.name == attr_name) return &a.value;
    return nullptr;
}

void Node::append(Node* child) { insertBefore(child, nullptr); }

void Node::insertBefore(Node* child, Node* before) {
    if (child->parent) child->parent->remove(child);
    child->parent = this;
    auto at = before ? std::find(children.begin(), children.end(), before) : children.end();
    children.insert(at, child);
}

void Node::remove(Node* child) {
    auto at = std::find(children.begin(), children.end(), child);
    if (at != children.end()) children.erase(at);
    child->parent = nullptr;
}

Node* NodeStore::make(NodeType type) {
    const size_t at = single_.size() + (blocks_.empty() ? 0 : (blocks_.size() - 1) * kPerBlock + blocks_.back().made);
    Node* n = nullptr;
    if (single_.size() < kSingle) {
        n = single_.emplace_back(std::make_unique<Node>()).get();
    } else {
        if (blocks_.empty() || blocks_.back().made == kPerBlock) {
            const size_t in_chunk = blocks_.size() % kChunkBlocks;
            if (in_chunk == 0) {
                chunks_.reserve(chunks_.size() + 1);
                void* chunk = mmap(nullptr, kChunkBlocks * kBlockBytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
                if (chunk == MAP_FAILED) throw std::bad_alloc();
                chunks_.push_back(chunk);
            }
            blocks_.push_back({reinterpret_cast<Node*>(static_cast<char*>(chunks_.back()) + in_chunk * kBlockBytes)});
        }
        Block& b = blocks_.back();
        n = new (b.nodes + b.made) Node();
        ++b.made;
    }
    n->type = type;
    n->place_ = static_cast<uint32_t>(at);
    return n;
}

void NodeStore::letGo(Node* n) noexcept {
    if (n->let_go_) return;
    const uint32_t place = n->place_;
    const NodeType type = n->type;
    std::destroy_at(n);
    new (n) Node();
    n->type = type;
    n->place_ = place;
    n->let_go_ = true;
    if (place < kSingle) return;
    Block& b = blocks_[(place - kSingle) / kPerBlock];
    if (++b.gone < kPerBlock) return;
    // (Fresh pages in their place, that are nowhere till they're touched. If that can't be had,
    // it stays as it is.)
    for (size_t i = 0; i < kPerBlock; ++i) std::destroy_at(b.nodes + i);
    if (mmap(b.nodes, kBlockBytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED)
        std::fill_n(reinterpret_cast<char*>(b.nodes), kBlockBytes, '\0');
    b.given_back = true;
}

size_t NodeStore::blocksHeld() const noexcept {
    return static_cast<size_t>(std::count_if(blocks_.begin(), blocks_.end(), [](const Block& b) { return !b.given_back; }));
}

NodeStore::~NodeStore() {
    for (const Block& b : blocks_)
        if (!b.given_back)
            for (size_t i = 0; i < b.made; ++i) std::destroy_at(b.nodes + i);
    for (void* chunk : chunks_) munmap(chunk, kChunkBlocks * kBlockBytes);
}

std::string Node::textContent() const {
    std::string out;
    std::vector<const Node*> todo(children.rbegin(), children.rend());
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (n->type == NodeType::Text) out += n->data;
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
    }
    return out;
}

const Node* Node::containingShadowRoot() const noexcept {
    const Node* n = this;
    while (n->parent) n = n->parent;
    return n->type == NodeType::Fragment && n->shadow_host ? n : nullptr;
}

Node* detailsToggledBy(Node* target) noexcept {
    for (Node* n = target; n; n = n->parent ? n->parent : n->shadow_host) {
        if (n->type != NodeType::Element) continue;
        if ((n->isHtml("a") && n->attr("href")) || n->isHtml("button") || n->isHtml("input") || n->isHtml("select") ||
            n->isHtml("textarea") || n->isHtml("label"))
            return nullptr;
        if (!n->isHtml("summary")) continue;
        Node* details = n->parent;
        if (!details || !details->isHtml("details")) return nullptr;
        for (Node* c : details->children)
            if (c->isHtml("summary")) return c == n ? details : nullptr;
        return nullptr;
    }
    return nullptr;
}

namespace {

std::string slotName(const Node* n) {
    const std::string* v = n->attr(n->isHtml("slot") ? "name" : "slot");
    return v ? *v : std::string{};
}

// The first <slot> in tree order in `root`'s tree with this name.
const Node* firstSlotNamed(const Node* root, const std::string& name) {
    std::vector<const Node*> todo(root->children.rbegin(), root->children.rend());
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (n->isHtml("slot") && slotName(n) == name) return n;
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
    }
    return nullptr;
}

}  // namespace

void assignedNodes(const Node* slot, std::vector<const Node*>& out) {
    const Node* root = slot->containingShadowRoot();
    if (!root) return;
    const Node* host = root->shadow_host;
    const std::string name = slotName(slot);
    if (firstSlotNamed(root, name) != slot) return;
    for (const Node* c : host->children) {
        if (c->type == NodeType::Text) {
            if (name.empty()) out.push_back(c);
        } else if (c->isElement() && slotName(c) == name) {
            out.push_back(c);
        }
    }
}

Node* assignedSlot(const Node* child) {
    const Node* root = child->parent ? child->parent->shadow_root : nullptr;
    if (!root || (child->type != NodeType::Text && !child->isElement())) return nullptr;
    return const_cast<Node*>(firstSlotNamed(root, child->isElement() ? slotName(child) : std::string{}));
}

void composedChildren(const Node* n, std::vector<const Node*>& out) {
    out.clear();
    if (n->shadow_root) {
        out.assign(n->shadow_root->children.begin(), n->shadow_root->children.end());
        return;
    }
    if (n->isHtml("slot") && n->containingShadowRoot()) {
        assignedNodes(n, out);
        if (!out.empty()) return;
    }
    out.assign(n->children.begin(), n->children.end());
}

void attachDeclarativeShadowRoots(Document& doc) {
    std::vector<Node*> todo{doc.root()};
    std::vector<Node*> templates;
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (n->isHtml("template") && n->attr("shadowrootmode") && n->parent && n->parent->isElement()) templates.push_back(n);
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        if (n->template_content) todo.push_back(n->template_content);
    }
    // Innermost first, so a nested declarative root lands in its own template's content.
    for (auto it = templates.rbegin(); it != templates.rend(); ++it) {
        Node* t = *it;
        Node* host = t->parent;
        if (!host || host->shadow_root) continue;
        const std::string mode = *t->attr("shadowrootmode");
        if (mode != "open" && mode != "closed") continue;
        Node* root = doc.make(NodeType::Fragment);
        root->shadow_host = host;
        root->shadow_open = mode == "open";
        if (Node* content = t->template_content) {
            const std::vector<Node*> kids = content->children;
            for (Node* k : kids) root->append(k);
        }
        host->shadow_root = root;
        host->remove(t);
    }
}

Document::Document() {
    root_ = make(NodeType::Document);
}

Node* Document::documentElement() const noexcept {
    for (Node* c : root_->children)
        if (c->isElement()) return c;
    return nullptr;
}

static Node* childNamed(const Node* parent, std::string_view tag) {
    if (parent)
        for (Node* c : parent->children)
            if (c->isHtml(tag)) return c;
    return nullptr;
}

Node* Document::body() const noexcept { return childNamed(documentElement(), "body"); }
Node* Document::head() const noexcept { return childNamed(documentElement(), "head"); }

// ── Serialization ─────────────────────────────────────────────────────────────

static bool isVoid(std::string_view t) {
    static constexpr std::string_view v[] = {"area", "base", "basefont", "bgsound", "br", "col", "embed", "frame",
                                             "hr", "img", "input", "keygen", "link", "meta", "param", "source",
                                             "track", "wbr"};
    return std::find(std::begin(v), std::end(v), t) != std::end(v);
}

static bool isLiteralText(std::string_view t) {
    static constexpr std::string_view v[] = {"style", "script", "xmp", "iframe", "noembed", "noframes", "plaintext"};
    return std::find(std::begin(v), std::end(v), t) != std::end(v);
}

static void escapeInto(std::string& out, std::string_view s, bool in_attribute) {
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '&') out += "&amp;";
        else if (static_cast<unsigned char>(c) == 0xC2 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0xA0) {
            out += "&nbsp;";
            ++i;
        }
        else if (in_attribute && c == '"') out += "&quot;";
        else if (!in_attribute && c == '<') out += "&lt;";
        else if (!in_attribute && c == '>') out += "&gt;";
        else out += c;
    }
}

// Explicit stack: a tree can end up deeper than the open-element limit (the
// adoption agency can nest), and a page mustn't be able to overflow ours.
static void serializeInto(std::string& out, const Node& top) {
    struct Item { const Node* node; bool closing; };
    std::vector<Item> todo;
    const auto pushChildren = [&](const Node& n) {
        const Node& from = n.template_content ? *n.template_content : n;
        for (auto it = from.children.rbegin(); it != from.children.rend(); ++it) todo.push_back({*it, false});
    };
    pushChildren(top);
    while (!todo.empty()) {
        const Item item = todo.back();
        todo.pop_back();
        const Node& n = *item.node;
        if (item.closing) {
            out += "</" + n.name + ">";
            continue;
        }
        switch (n.type) {
            case NodeType::Text: {
                const Node* p = n.parent;
                if (p && p->isElement() && p->ns == Namespace::Html && isLiteralText(p->name)) out += n.data;
                else escapeInto(out, n.data, false);
                break;
            }
            case NodeType::Comment:
                out += "<!--" + n.data + "-->";
                break;
            case NodeType::Doctype:
                out += "<!DOCTYPE " + n.name + ">";
                break;
            case NodeType::Element:
                out += "<" + n.name;
                for (const auto& a : n.attrs) {
                    out += " " + a.name + "=\"";
                    escapeInto(out, a.value, true);
                    out += "\"";
                }
                out += ">";
                if (n.ns == Namespace::Html && isVoid(n.name)) break;
                todo.push_back({&n, true});
                pushChildren(n);
                break;
            default:
                break;
        }
    }
}

std::string serializeChildren(const Node& node) {
    std::string out;
    serializeInto(out, node);
    return out;
}

std::string serializeDocument(const Document& doc) {
    return serializeChildren(*doc.root());
}

}  // namespace fbx::xweb
