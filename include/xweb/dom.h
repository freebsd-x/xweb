#pragma once

// The document tree. A Document owns every node it ever made, so the parser can
// move nodes around (it has to) and nothing dangles or recurses on destruction.

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xweb {

// A script's stylesheet's text: never changed, so the same pointer is the same text.
using SheetText = std::shared_ptr<const std::string>;

// (A node of nothing but zeroes, whose block has been given back, is an empty comment: NodeStore.)
enum class NodeType { Comment, Document, Doctype, Element, Text, Fragment };
enum class Namespace { Html, Svg, MathMl, Other };

// An element or attribute read as XML (DOMParser's application/xml): its namespace, by
// URI, and the prefix and local part of its name (`name` keeps the qualified one).
struct XmlName {
    std::string uri, prefix, local;
};

struct Attribute {
    std::string name;
    std::string value;
};

struct ScriptMotions;   // (animation.h)

// What few nodes have: kept apart, so that the many don't pay for it.
struct NodeRare {
    std::string public_id, system_id;     // doctype only
    std::vector<SheetText> adopted_css;   // a shadow root's adoptedStyleSheets, as text; a <style>'s or
                                          // <link>'s rules added through its sheet (insertRule)
    std::shared_ptr<const XmlName> xml;   // an element of an XML document
    std::shared_ptr<const ScriptMotions> motions;   // what a script animates of it (Element.animate); null: nothing
};

class Node {
public:
    NodeType type = NodeType::Element;
    Namespace ns = Namespace::Html;
    std::string name;        // tag name (lower case in HTML), or the doctype's name
    std::string data;        // text or comment contents
    std::vector<Attribute> attrs;
    Node* parent = nullptr;
    std::vector<Node*> children;
    Node* template_content = nullptr;   // <template>'s children live here
    bool template_contents = false;     // that fragment: what's in it isn't the page's (inert: no custom elements upgraded)
    // Shadow DOM: a host's shadow root (a Fragment), and a shadow root's host.
    Node* shadow_root = nullptr;
    Node* shadow_host = nullptr;
    Node* template_host = nullptr;   // the <template> this fragment is the content of
    bool shadow_open = true;            // a shadow root's mode
    bool own_rules = false;             // a <style> or <link>: those are all its rules, a script having changed
                                        // them; what's in its text or file no longer counts
    // A custom element's state: 0 none (or not yet looked at), 1 undefined (a custom
    // element name waiting for its definition), 2 custom (upgraded), 3 failed.
    uint8_t custom_state = 0;
    // A styling's own (StyleResolver::cache): which one marked it last, and where its
    // record of it is. (Another's mark is just another's: worked out again.)
    mutable uint32_t style_mark = 0, style_slot = 0;
    bool dialog_modal = false;   // a <dialog> opened by showModal(): in the top layer, with a ::backdrop
    uint8_t full_screen = 0;     // 1: shown by itself on the whole screen (requestFullscreen), 2: holds the one that is
    bool mixed = false;          // a check box neither on nor off (its indeterminate, set by a script)
    bool targeted = false;       // what the address's #name names (:target, setTarget())
    bool answered = false;       // a field changed by whoever's at the page, or sent with its form (:user-invalid)
    bool was_password = false;   // a field that was a password's before a script changed its type ("Show password")
    bool popover_open = false;   // a [popover] element shown (showPopover, a popovertarget button)
    uint32_t motions_serial = 0;                    // another for each change of those; 0: none
    // What selectors see of it that isn't in its attributes (:defined, :modal,
    // :popover-open, :fullscreen, :indeterminate, :target, :user-invalid): in the prints styles and layouts are kept by.
    [[nodiscard]] uint64_t state() const noexcept {
        return custom_state | uint64_t{full_screen} << 8 | uint64_t{dialog_modal} << 16 | uint64_t{popover_open} << 17 | uint64_t{mixed} << 18 | uint64_t{targeted} << 19 | uint64_t{answered} << 20 | uint64_t{motions_serial} << 32;
    }

    // Its rare parts: to look at (one for all that have none), or to change (made then).
    [[nodiscard]] const NodeRare& rare() const noexcept {
        static const NodeRare none;
        return rare_ ? *rare_ : none;
    }
    [[nodiscard]] NodeRare& makeRare() {
        if (!rare_) rare_ = std::make_unique<NodeRare>();
        return *rare_;
    }
    [[nodiscard]] const XmlName* xml() const noexcept { return rare_ ? rare_->xml.get() : nullptr; }
    [[nodiscard]] const ScriptMotions* motions() const noexcept { return rare_ ? rare_->motions.get() : nullptr; }

    [[nodiscard]] bool isElement() const noexcept { return type == NodeType::Element; }
    [[nodiscard]] bool isHtml(std::string_view tag) const noexcept {
        return type == NodeType::Element && ns == Namespace::Html && name == tag;
    }
    [[nodiscard]] const std::string* attr(std::string_view attr_name) const noexcept;

    void append(Node* child);
    void insertBefore(Node* child, Node* before);   // before == nullptr appends
    void remove(Node* child);

    // All descendant text, in order. Doesn't recurse, so depth can't overflow it.
    [[nodiscard]] std::string textContent() const;

    // The shadow root this node's tree hangs from, or null if it's in the document's tree.
    [[nodiscard]] const Node* containingShadowRoot() const noexcept;

private:
    friend class NodeStore;
    std::unique_ptr<NodeRare> rare_;
    uint32_t place_ = 0;    // which of its document's it is
    bool let_go_ = false;
};

// The children a node has in the composed tree, the one that's rendered: a shadow host's
// are its shadow root's children; a <slot>'s are the host's children assigned to it (or
// its own, when none are); anyone else's are its own.
void composedChildren(const Node* n, std::vector<const Node*>& out);
// What a <slot> in a shadow tree has assigned: its host's children that name it (text
// and unnamed elements go to the unnamed slot), each to the first such slot.
void assignedNodes(const Node* slot, std::vector<const Node*>& out);
// The <slot> a shadow host's child is shown in; null if none.
[[nodiscard]] Node* assignedSlot(const Node* child);
// The <details> a click on `target` opens or closes: the one whose summary it's in,
// unless a link or control nearer it takes the click. Null if none.
[[nodiscard]] Node* detailsToggledBy(Node* target) noexcept;
// <template shadowrootmode=open|closed> in a parsed document: its content becomes its
// parent's shadow root, as declarative shadow DOM has it.
void attachDeclarativeShadowRoots(class Document& doc);

// Whether `el` is `n` or what it's in, shadow trees' hosts among those.
[[nodiscard]] inline bool isOrHolds(const Node* el, const Node* n) {
    for (; n; n = n->parent ? n->parent : n->shadow_host)
        if (n == el) return true;
    return false;
}

// Whether an <img> is to be fetched only when it comes near what's shown.
[[nodiscard]] inline bool loadsLazily(const Node* img) {
    const std::string* v = img->attr("loading");
    return v && v->size() == 4 && (*v)[0] != '\0' && std::equal(v->begin(), v->end(), "lazy", [](char a, char b) { return (a | 0x20) == b; });
}

// A document's nodes, where they stay as long as it does: what may still name one that has gone
// (a layout or a style not made again yet) always finds a node there. The first ones each by
// itself, for the many small documents; a page's later ones in blocks, whose memory goes back
// to the system once all in one have been let go of. Reading one then finds zeroes, an empty comment.
// (Its addresses stay this store's, and no other node is ever made there. Given back by the thread
// scripts run on, the window's, as that's the one that reads nodes.)
class NodeStore {
public:
    NodeStore() = default;
    ~NodeStore();
    NodeStore(const NodeStore&) = delete;
    NodeStore& operator=(const NodeStore&) = delete;
    Node* make(NodeType type);
    // One taken out of the page that nothing can come to again: all it held goes.
    void letGo(Node* n) noexcept;
    [[nodiscard]] size_t blocksHeld() const noexcept;   // (for tests: those not given back)

private:
    static constexpr size_t kSingle = 1000, kBlockBytes = 16384, kChunkBlocks = 64;
    static constexpr size_t kPerBlock = kBlockBytes / sizeof(Node);
    struct Block {
        Node* nodes = nullptr;
        uint32_t made = 0, gone = 0;
        bool given_back = false;
    };
    std::vector<std::unique_ptr<Node>> single_;
    std::vector<Block> blocks_;
    std::vector<void*> chunks_;   // what blocks are cut from, kChunkBlocks each
};

class Document {
public:
    Document();
    // A document whose tree is kept elsewhere (a blank frame's, among its page's nodes):
    // this only looks at it, and mustn't outlive it.
    explicit Document(Node* elsewhere) : root_(elsewhere) {}
    [[nodiscard]] Node* root() const noexcept { return root_; }
    [[nodiscard]] Node* make(NodeType type) { return nodes_->make(type); }
    void letGo(Node* n) noexcept { nodes_->letGo(n); }
    [[nodiscard]] const NodeStore& nodes() const noexcept { return *nodes_; }
    [[nodiscard]] Node* documentElement() const noexcept;
    [[nodiscard]] Node* body() const noexcept;
    [[nodiscard]] Node* head() const noexcept;
    bool quirks = false;
    bool limited_quirks = false;   // ("almost standards": a few quirks only, as of line heights)
    bool scripting = false;   // parsed for a page whose scripts run: <noscript> isn't shown

private:
    std::unique_ptr<NodeStore> nodes_ = std::make_unique<NodeStore>();
    Node* root_;
};

// HTML's serialization of a node's children (element.innerHTML).
[[nodiscard]] std::string serializeChildren(const Node& node);
// The whole document, as a browser would print it: doctype, then <html>.
[[nodiscard]] std::string serializeDocument(const Document& doc);

}  // namespace fbx::xweb
