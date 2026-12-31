// The DOM's newer parts, bound to the page's tree: an interface per element (HTMLDivElement
// and the rest, for instanceof and for the members only some elements have), custom
// elements and their reactions, shadow roots and slots, MutationObserver, constructible
// stylesheets, DocumentFragment and <template>'s content.

#include "script_impl.h"
#include "xweb/focus.h"
#include "style_check.h"
#include "xweb/picture.h"
#include "xweb/web_crypto.h"

#include <zlib.h>

#include <stdlib.h>

namespace fbx::xweb {

namespace {

// HTML elements' interfaces, by tag. Those not here are HTMLElement (or, for names that
// aren't HTML's, HTMLUnknownElement).
// SVG elements' interfaces: tag, interface, and the interface it's under (null: SVGElement).
struct SvgInterface {
    const char* tag;
    const char* iface;
    const char* parent;
};
constexpr SvgInterface kSvgInterfaces[] = {
    {"svg", "SVGSVGElement", "SVGGraphicsElement"}, {"g", "SVGGElement", "SVGGraphicsElement"},
    {"a", "SVGAElement", "SVGGraphicsElement"}, {"use", "SVGUseElement", "SVGGraphicsElement"},
    {"image", "SVGImageElement", "SVGGraphicsElement"}, {"defs", "SVGDefsElement", "SVGGraphicsElement"},
    {"switch", "SVGSwitchElement", "SVGGraphicsElement"}, {"foreignObject", "SVGForeignObjectElement", "SVGGraphicsElement"},
    {"path", "SVGPathElement", "SVGGeometryElement"}, {"rect", "SVGRectElement", "SVGGeometryElement"},
    {"circle", "SVGCircleElement", "SVGGeometryElement"}, {"ellipse", "SVGEllipseElement", "SVGGeometryElement"},
    {"line", "SVGLineElement", "SVGGeometryElement"}, {"polyline", "SVGPolylineElement", "SVGGeometryElement"},
    {"polygon", "SVGPolygonElement", "SVGGeometryElement"},
    {"text", "SVGTextElement", "SVGTextContentElement"}, {"tspan", "SVGTSpanElement", "SVGTextContentElement"},
    {"textPath", "SVGTextPathElement", "SVGTextContentElement"},
    {"linearGradient", "SVGLinearGradientElement", "SVGGradientElement"}, {"radialGradient", "SVGRadialGradientElement", "SVGGradientElement"},
    {"stop", "SVGStopElement", nullptr}, {"symbol", "SVGSymbolElement", nullptr}, {"clipPath", "SVGClipPathElement", nullptr},
    {"mask", "SVGMaskElement", nullptr}, {"pattern", "SVGPatternElement", nullptr}, {"marker", "SVGMarkerElement", nullptr},
    {"filter", "SVGFilterElement", nullptr}, {"title", "SVGTitleElement", nullptr}, {"desc", "SVGDescElement", nullptr},
    {"style", "SVGStyleElement", nullptr}, {"script", "SVGScriptElement", nullptr}, {"metadata", "SVGMetadataElement", nullptr},
    {"view", "SVGViewElement", nullptr},
};

const std::pair<const char*, const char*> kInterfaces[] = {
    {"a", "HTMLAnchorElement"}, {"area", "HTMLAreaElement"}, {"audio", "HTMLAudioElement"}, {"br", "HTMLBRElement"},
    {"base", "HTMLBaseElement"}, {"body", "HTMLBodyElement"}, {"button", "HTMLButtonElement"}, {"canvas", "HTMLCanvasElement"},
    {"dl", "HTMLDListElement"}, {"data", "HTMLDataElement"}, {"datalist", "HTMLDataListElement"}, {"details", "HTMLDetailsElement"},
    {"dialog", "HTMLDialogElement"}, {"div", "HTMLDivElement"}, {"embed", "HTMLEmbedElement"}, {"fieldset", "HTMLFieldSetElement"},
    {"form", "HTMLFormElement"}, {"h1", "HTMLHeadingElement"}, {"h2", "HTMLHeadingElement"}, {"h3", "HTMLHeadingElement"},
    {"h4", "HTMLHeadingElement"}, {"h5", "HTMLHeadingElement"}, {"h6", "HTMLHeadingElement"}, {"head", "HTMLHeadElement"},
    {"hr", "HTMLHRElement"}, {"html", "HTMLHtmlElement"}, {"iframe", "HTMLIFrameElement"}, {"img", "HTMLImageElement"},
    {"input", "HTMLInputElement"}, {"li", "HTMLLIElement"}, {"label", "HTMLLabelElement"}, {"legend", "HTMLLegendElement"},
    {"link", "HTMLLinkElement"}, {"map", "HTMLMapElement"}, {"menu", "HTMLMenuElement"}, {"meta", "HTMLMetaElement"},
    {"meter", "HTMLMeterElement"}, {"del", "HTMLModElement"}, {"ins", "HTMLModElement"}, {"object", "HTMLObjectElement"},
    {"ol", "HTMLOListElement"}, {"optgroup", "HTMLOptGroupElement"}, {"option", "HTMLOptionElement"}, {"output", "HTMLOutputElement"},
    {"p", "HTMLParagraphElement"}, {"param", "HTMLParamElement"}, {"picture", "HTMLPictureElement"}, {"pre", "HTMLPreElement"},
    {"listing", "HTMLPreElement"}, {"xmp", "HTMLPreElement"}, {"progress", "HTMLProgressElement"}, {"q", "HTMLQuoteElement"},
    {"blockquote", "HTMLQuoteElement"}, {"script", "HTMLScriptElement"}, {"select", "HTMLSelectElement"}, {"slot", "HTMLSlotElement"},
    {"source", "HTMLSourceElement"}, {"span", "HTMLSpanElement"}, {"style", "HTMLStyleElement"}, {"caption", "HTMLTableCaptionElement"},
    {"td", "HTMLTableCellElement"}, {"th", "HTMLTableCellElement"}, {"col", "HTMLTableColElement"}, {"colgroup", "HTMLTableColElement"},
    {"table", "HTMLTableElement"}, {"tr", "HTMLTableRowElement"}, {"thead", "HTMLTableSectionElement"}, {"tbody", "HTMLTableSectionElement"},
    {"tfoot", "HTMLTableSectionElement"}, {"template", "HTMLTemplateElement"}, {"textarea", "HTMLTextAreaElement"},
    {"time", "HTMLTimeElement"}, {"title", "HTMLTitleElement"}, {"track", "HTMLTrackElement"}, {"ul", "HTMLUListElement"},
    {"video", "HTMLVideoElement"},
};

// Tags that are HTML's own and simply HTMLElement.
const char* const kPlainHtml[] = {"abbr", "address", "article", "aside", "b", "bdi", "bdo", "cite", "code", "dd", "dfn", "dt", "em",
                                  "figcaption", "figure", "footer", "header", "hgroup", "i", "kbd", "main", "mark", "nav", "noscript",
                                  "rp", "rt", "ruby", "s", "samp", "search", "section", "small", "strong", "sub", "summary", "sup",
                                  "u", "var", "wbr", "acronym", "basefont", "big", "center", "nobr", "noembed", "noframes", "plaintext",
                                  "rb", "rtc", "strike", "tt"};

bool validCustomName(const std::string& n) {
    if (n.empty() || !(n[0] >= 'a' && n[0] <= 'z') || n.find('-') == std::string::npos) return false;
    for (char c : n)
        if (c >= 'A' && c <= 'Z') return false;
    for (const char* reserved : {"annotation-xml", "color-profile", "font-face", "font-face-src", "font-face-uri", "font-face-format",
                                 "font-face-name", "missing-glyph"})
        if (n == reserved) return false;
    return true;
}

// A <style> with another text has a new sheet: what a script did to the old one's rules is gone.
void newSheet(Node* style) {
    if (!style->rare().adopted_css.empty()) style->makeRare().adopted_css.clear();
    style->own_rules = false;
}

// Every element under `root` (itself too), shadow trees included, in tree order.
void shadowIncluding(Node* root, std::vector<Node*>& out) {
    std::vector<Node*> todo{root};
    while (!todo.empty() && out.size() < 1'000'000) {
        Node* n = todo.back();
        todo.pop_back();
        if (n->isElement()) out.push_back(n);
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        if (n->shadow_root) todo.push_back(n->shadow_root);
    }
}

}  // namespace

// ── MutationObserver's bookkeeping ──

void PageScript::Impl::domRoots(std::vector<Value>& roots) {
    for (auto& [name, def] : custom_definitions) {
        roots.push_back(Value::object(def.ctor));
        roots.push_back(Value::object(def.proto));
        for (const Value& v : {def.connected, def.disconnected, def.adopted, def.attribute_changed}) roots.push_back(v);
    }
    for (auto& [name, p] : when_defined) roots.push_back(Value::object(p));
    for (auto& o : observers) {
        if (!o->records.empty()) roots.push_back(Value::object(o->object));   // (else by what it observes: treeTies)
        for (Object* r : o->records) roots.push_back(Value::object(r));
    }
    for (auto& [node, arr] : adopters) roots.push_back(Value::object(arr));
    for (auto& [sheet, text] : sheet_texts) roots.push_back(Value::object(sheet));
}

void PageScript::Impl::listTrees() {
    Trees& t = *trees;
    t.listed = true;
    const auto keep = [&](const Node* n) { if (n) t.kept.insert(treeTop(n)); };
    keep(doc.root());
    for (auto& [d, f] : frame_scopes) keep(d), keep(f.iframe);
    // Those with something still to come, which nothing of the script's may refer to.
    for (const Node* n : script_images) keep(n);
    for (const Node* n : load_scripts) keep(n);
    for (const Node* n : written_scripts) keep(n);
    for (const Node* n : to_run) keep(n);
    for (const Node* n : slot_roots_dirty) keep(n);
    for (const Node* n : full) keep(n);
    for (const Node* n : scrolled_boxes) keep(n);
    for (auto& [dialog, from] : dialogs_from) keep(dialog), keep(from);
    for (auto& [n, when] : scrolling) keep(n);
    for (const Node* n : selection_news) keep(n);
    for (auto& [n, was] : toggled) keep(n);
    for (auto& [n, ok] : sheet_events) keep(n);
    for (auto& [n, text] : made_writes) keep(n);
    for (auto& [ctor, n] : upgrade_candidates) keep(n);
    // Those something may be said of yet: the pointer, the keyboard, what's selected.
    for (const Node* n : {pointer.locked, pointer.wanted, pointer.captured, pointer.left, typing.field, write_tail, current_script}) keep(n);
    keep(write_tail_for);
    if (host.forms) keep(host.forms->focused), keep(host.forms->hovered), keep(host.forms->pressed);
    if (told_page_selection) keep(told_page_selection->anchor), keep(told_page_selection->focus);
    t.objects.reserve(wrappers.size() + style_wrappers.size() + classlist_wrappers.size() + attrmaps.size());
    for (auto& [n, w] : wrappers) {
        const Node* const top = treeTop(n);
        t.objects.emplace_back(top, w);
        // (A script or a sheet may be on its way, a player playing, out of the page too.)
        if (n->ns == Namespace::Html && (n->name == "script" || n->name == "link" || n->name == "audio" || n->name == "video" || n->name == "iframe"))
            t.kept.insert(top);
    }
    for (const auto* map : {&style_wrappers, &classlist_wrappers})
        for (auto& [n, w] : *map) t.objects.emplace_back(treeTop(n), w);
    for (auto& [n, m] : attrmaps)
        if (m.map) t.objects.emplace_back(treeTop(n), m.map);
}

// Any of a tree's objects referred to keeps all of them (its other elements are reached
// from that one), and what observes the tree.
void PageScript::Impl::treeTies(std::vector<Value>& more) {
    if (!trees) return;
    Trees& t = *trees;
    if (!t.listed) listTrees();
    for (auto& [top, o] : t.objects)
        if (o->marked) t.kept.insert(top);
    std::erase_if(t.objects, [&](const auto& e) {
        if (!t.kept.contains(e.first)) return false;
        more.push_back(Value::object(e.second));
        return true;
    });
    for (auto& [n, list] : registrations)
        if (t.kept.contains(treeTop(n)))
            for (const Registration& r : list) more.push_back(Value::object(r.observer->object));
}

void PageScript::Impl::treeSweep() {
    if (!trees) return;
    for (auto& [n, w] : wrappers)
        if (!w->marked)
            if (Node* top = const_cast<Node*>(treeTop(n)); top != doc.root() && !taken_out.contains(top)) left_over.try_emplace(top, false);
    for (auto* map : {&wrappers, &style_wrappers, &classlist_wrappers})
        std::erase_if(*map, [](const auto& e) { return !e.second->marked; });
    std::erase_if(attrmaps, [](const auto& e) { return e.second.map && !e.second.map->marked; });
    // (A canvas out of the page that nothing can draw on or read again: its pixels.)
    std::erase_if(canvases, [&](const auto& e) { return !e.second->gl && !wrappers.contains(e.first) && !trees->kept.contains(treeTop(e.first)); });
    std::erase_if(sheet_rules, [](const auto& e) { return !e.first->marked; });
    std::erase_if(registrations, [](auto& e) {
        std::erase_if(e.second, [](const Registration& r) { return !r.observer->object->marked; });
        return e.second.empty();
    });
    std::erase_if(observers, [](const auto& o) { return !o->object->marked; });
    letGoTrees();
    trees.reset();
}

// What's in the trees out of the page that nothing refers to: text, attributes, the lists of
// what's in what. A page that goes on for hours putting new messages in the old ones' place kept
// every one there ever was.
void PageScript::Impl::letGoTrees() {
    // (While it loads, the parser and document.write may still be in one. And with more style
    // objects than are listed, one may name an element unseen.)
    if (ready_state != "complete" || style_wrappers.size() >= 200000 || classlist_wrappers.size() >= 200000) return;
    // What has a life of its own, or is known by more than its element.
    static const std::unordered_set<std::string_view> kStay{"script", "style", "link", "canvas", "audio", "video", "iframe", "frame", "object", "embed", "base"};
    std::unordered_set<const Node*> gone;
    std::vector<const Node*> all;
    std::vector<Node*> tree;
    for (auto it = left_over.begin(); it != left_over.end();) {
        Node* const top = it->first;
        if (treeTop(top) != top || top == doc.root() || gone.contains(top)) {   // (put somewhere again; or gone with that)
            it = left_over.erase(it);
            continue;
        }
        if (trees->kept.contains(top)) {
            it->second = false;
            ++it;
            continue;
        }
        if (!std::exchange(it->second, true)) {
            ++it;
            continue;
        }
        it = left_over.erase(it);
        tree.assign(1, top);
        bool stays = false;
        for (size_t i = 0; i < tree.size() && !stays; ++i) {
            Node* const n = tree[i];
            stays = n->isElement() && kStay.contains(n->name);
            tree.insert(tree.end(), n->children.begin(), n->children.end());
            if (n->shadow_root) tree.push_back(n->shadow_root);
            if (n->template_content) tree.push_back(n->template_content);
        }
        if (stays) continue;
        all.insert(all.end(), tree.begin(), tree.end());
        gone.insert(tree.begin(), tree.end());
    }
    if (all.empty()) return;
    if (host.let_go) host.let_go(all);
    for (const Node* n : all) {
        registrations.erase(n);
        slot_last.erase(n);
        told_selections.erase(n);
        image_fired.erase(n);
        if (host.forms) host.forms->forget(n);
        taken_out.erase(const_cast<Node*>(n));
        doc.letGo(const_cast<Node*>(n));
    }
    std::erase_if(adopters, [&](const auto& a) { return gone.contains(a.first); });
    ids_found.clear();
    imgs_by_source.clear();
    imgs_by_source_changes = ~uint64_t{0};
}

Object* PageScript::Impl::protoFor(const Node* n) {
    switch (n->type) {
        case NodeType::Document: return proto_document;
        case NodeType::Text: return proto_text;
        case NodeType::Comment: return proto_comment ? proto_comment : proto_text;
        case NodeType::Doctype: return proto_doctype ? proto_doctype : proto_node;
        case NodeType::Fragment: return n->shadow_host ? proto_shadow_root : proto_fragment ? proto_fragment : proto_node;
        default: break;
    }
    if (!proto_html_element) return proto_element;
    if (n->ns == Namespace::Svg) {
        for (const auto& [tag, iface, parent] : kSvgInterfaces)
            if (n->name == tag)
                if (const auto it = interface_protos.find(iface); it != interface_protos.end()) return it->second;
        return proto_svg_element;
    }
    if (n->ns != Namespace::Html) return proto_element;
    for (const auto& [tag, iface] : kInterfaces)
        if (n->name == tag) return interface_protos[iface];
    if (validCustomName(n->name)) return proto_html_element;
    for (const char* tag : kPlainHtml)
        if (n->name == tag) return proto_html_element;
    return proto_unknown;
}

// ── The keyboard, as asked for ──

// The first in `in` (not itself) that can have it and is shown: one that asks for it (autofocus), or any.
Node* PageScript::Impl::firstToFocus(Node* in, bool asked_only) {
    std::vector<Node*> els;
    shadowIncluding(in, els);
    size_t looked = 0;
    for (Node* n : els) {
        if (n == in || (asked_only && !n->attr("autofocus")) || !isFocusable(n)) continue;
        if (!asked_only)
            if (const std::string* index = n->attr("tabindex"); index && index->starts_with('-')) continue;
        if (++looked > 50) break;
        if (!host.rect) return n;
        if (const auto r = host.rect(n); r && r->w > 0 && r->h > 0) return n;
    }
    return nullptr;
}

// As the page opens: unless it has gone somewhere already, or is a frame's (whose page may be
// about something else), or was asked for a place of its own (#there).
void PageScript::Impl::focusAsAsked() {
    if (!host.focus || !host.forms || host.post_to_parent || parseUrl(host.url).has_fragment) return;
    std::vector<Node*> els;
    shadowIncluding(doc.root(), els);
    if (std::ranges::none_of(els, [](const Node* n) { return n->attr("autofocus") != nullptr; })) return;
    laterTask([this] {
        if (host.forms->focused) return;
        if (Node* n = firstToFocus(doc.root(), true)) host.focus(n);
    });
}

// ── Custom elements ──

const PageScript::Impl::CustomDefinition* PageScript::Impl::definitionFor(const Node* el) const {
    if (!el->isElement() || el->ns != Namespace::Html) return nullptr;
    if (const auto it = custom_definitions.find(el->name); it != custom_definitions.end() && it->second.local_name == el->name) return &it->second;
    if (const std::string* is = el->attr("is"))
        if (const auto it = custom_definitions.find(*is); it != custom_definitions.end() && it->second.local_name == el->name) return &it->second;
    return nullptr;
}

void PageScript::Impl::callReaction(Node* el, const Value& callback, std::vector<Value> args) {
    if (!rt.isCallable(callback)) return;
    try {
        rt.call(callback, wrap(el), args);
    } catch (const js::Thrown& t) {
        uncaught(t.value);   // reported, not thrown at whoever changed the tree
    }
}

void PageScript::Impl::upgrade(Node* el, const CustomDefinition& def) {
    if (el->custom_state == 2 || el->custom_state == 3) return;
    if (upgrade_candidates.size() > 64) return;
    upgrade_candidates.emplace_back(def.ctor, el);
    Value made;
    std::string failure;
    try {
        made = rt.construct(Value::object(def.ctor), {});
    } catch (const js::Thrown& t) {
        try {
            failure = "Uncaught " + js::describeValue(rt, t.value) + js::describeWhere(rt, t.value);
        } catch (const js::Thrown&) {
            failure = "Uncaught exception";
        }
    }
    upgrade_candidates.pop_back();
    if (failure.empty() && !(made.isObject() && made.asObject() == wrap(el).asObject()))
        failure = "TypeError: the custom element's constructor didn't give back the element being upgraded";
    if (!failure.empty()) {
        el->custom_state = 3;
        report(failure + " (<" + def.name + ">)");
        return;
    }
    el->custom_state = 2;
    // What :defined matches has changed, for it (and what's styled by it): restyled from
    // there, as for an attribute of its (its style key has the state). Not the whole page
    // (Daum's custom elements, upgraded one by one, restyled it each time).
    if (!inDocument(el)) changedOutside(el);
    else dirty.attribute(el);
    for (const std::string& name : def.observed)
        if (const std::string* v = el->attr(name)) callReaction(el, def.attribute_changed, {str(name), Value::null(), str(*v)});
    if (inDocument(el)) callReaction(el, def.connected, {});
}

// Elements made for the page but not in it (cloned into it, or parsed for it: importNode,
// innerHTML on what isn't in the page yet): those with a definition upgraded now, before
// the call that made them returns, as browsers do. A script sets their properties next
// (YouTube's templates, stamped with importNode: its title's text and its avatar's
// picture were set before the upgrade, as plain properties hiding the setters, and
// never shown).
void PageScript::Impl::upgradeMade(Node* root) {
    if (custom_definitions.empty() || !root) return;
    std::vector<Node*> els;
    shadowIncluding(root, els);
    for (Node* el : els)
        if (el->custom_state != 2 && el->custom_state != 3)
            if (const CustomDefinition* d = definitionFor(el)) upgrade(el, *d);
}

// A slot whose assigned nodes changed hears slotchange (bubbling, not composed) at the
// next microtask: a host's children coming or going or changing their slot attribute, a
// slot coming, going or renamed. Web components show or hide parts by it (microsoft.com's
// featured block kept its header hidden, waiting for one).
void PageScript::Impl::noteSlots(Node* root) {
    if (!root || !root->shadow_host) return;
    if (std::find(slot_roots_dirty.begin(), slot_roots_dirty.end(), root) == slot_roots_dirty.end()) slot_roots_dirty.push_back(root);
    if (slot_delivery_queued) return;
    slot_delivery_queued = true;
    Impl* self = this;
    Object* deliver = rt.newFunction(u"", 0, [self](Runtime&, const Value&, Args) {
        self->slot_delivery_queued = false;
        std::vector<Node*> roots;
        roots.swap(self->slot_roots_dirty);
        std::vector<Node*> changed;
        for (Node* root : roots) {
            std::vector<Node*> todo(root->children.rbegin(), root->children.rend());   // (tree order)
            while (!todo.empty() && changed.size() < 10000) {
                Node* n = todo.back();
                todo.pop_back();
                if (n->isHtml("slot")) {
                    std::vector<const Node*> now;
                    assignedNodes(n, now);
                    auto& last = self->slot_last[n];
                    if (now != last) {
                        last = std::move(now);
                        changed.push_back(n);
                    }
                }
                todo.insert(todo.end(), n->children.rbegin(), n->children.rend());   // (not into nested shadow roots)
            }
        }
        for (Node* slot : changed) self->fire(slot, u"slotchange", true, false);
        return Value::undefined();
    });
    rt.enqueueMicrotask(Value::object(deliver));
}

void PageScript::Impl::afterInsert(Node* parent, Node* child, Node* prev, Node* next) {
    if (parent->isHtml("style")) newSheet(parent);
    queueMutation(u"childList", parent, {child}, {}, prev, next, nullptr, nullptr);
    if (parent->shadow_root) noteSlots(parent->shadow_root);
    if (Node* r = parent->shadow_host ? parent : const_cast<Node*>(parent->containingShadowRoot())) noteSlots(r);
    if (!inDocument(parent)) {
        // A blank frame's document: its scripts run, as that frame's.
        if (Object* scope = frameScopeOf(parent)) scriptsInserted(child, scope);
        return;
    }
    scriptsInserted(child);
    if (custom_definitions.empty()) return;
    std::vector<Node*> els;
    shadowIncluding(child, els);
    for (Node* el : els) {
        if (!inDocument(el)) continue;   // a reaction moved it out again
        if (el->custom_state == 2) {
            if (const CustomDefinition* def = definitionFor(el)) callReaction(el, def->connected, {});
        } else if (const CustomDefinition* def = definitionFor(el)) {
            upgrade(el, *def);
        }
    }
}

void PageScript::Impl::afterRemove(Node* parent, Node* child, Node* prev, Node* next, bool was_connected) {
    if (parent->isHtml("style")) newSheet(parent);
    taken_out.insert(child);
    queueMutation(u"childList", parent, {}, {child}, prev, next, nullptr, nullptr);
    if (parent->shadow_root) noteSlots(parent->shadow_root);
    if (Node* r = parent->shadow_host ? parent : const_cast<Node*>(parent->containingShadowRoot())) noteSlots(r);
    if (!was_connected || custom_definitions.empty()) return;
    std::vector<Node*> els;
    shadowIncluding(child, els);
    for (Node* el : els)
        if (el->custom_state == 2)
            if (const CustomDefinition* def = definitionFor(el)) callReaction(el, def->disconnected, {});
}

void PageScript::Impl::afterAttr(Node* n, const std::string& name, const std::string* old) {
    if (name == "href" && n->isHtml("link")) newSheet(n);
    if (name == "type" && old && n->isHtml("input") && old->size() == 8 &&
        std::ranges::equal(*old, std::string_view("password"), {}, [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; })) n->was_password = true;
    if (name == "id") ids_found.clear();
    if (names_known && (name == "id" || name == "name"))
        if (const std::string* v = n->attr(name)) names_ever.insert(*v);
    ++dom_version;
    if (name == "open" && n->isHtml("details") && !old != !n->attr(name) && toggled.size() < 10000 &&
        std::ranges::find(toggled, n, &std::pair<Node*, bool>::first) == toggled.end())
        toggled.emplace_back(n, old != nullptr);
    queueMutation(u"attributes", n, {}, {}, nullptr, nullptr, &name, old);
    if (name == "slot" && n->parent && n->parent->shadow_root) noteSlots(n->parent->shadow_root);
    if (name == "name" && n->isHtml("slot")) noteSlots(const_cast<Node*>(n->containingShadowRoot()));
    // An image a script points somewhere loads whether or not it's in the page (new
    // Image() for a canvas, preloading): its load event comes when it has.
    if ((name == "src" || name == "srcset") && n->isHtml("img")) image_fired.erase(n);   // its next source has its own event
    if ((name == "src" || name == "srcset" || name == "crossorigin") && n->isHtml("img") && host.load_image)
        if (const std::optional<std::string> src = imageSourceOf(n, {host.viewport_w, host.viewport_h})) {
            if (std::find(script_images.begin(), script_images.end(), n) == script_images.end() && script_images.size() < 10000)
                script_images.push_back(n);
            if (!loadsLazily(n)) {
                const std::string url = resolveUrl(host.base, *src);
                host.load_image(url, n->attr("crossorigin") != nullptr);
                if (!load_said && host.image_pending) load_images.insert(url);
            }
        }
    if (n->custom_state != 2) return;
    const CustomDefinition* def = definitionFor(n);
    if (!def || std::find(def->observed.begin(), def->observed.end(), name) == def->observed.end()) return;
    const std::string* now = n->attr(name);
    callReaction(n, def->attribute_changed, {str(name), old ? str(*old) : Value::null(), now ? str(*now) : Value::null()});
}

void PageScript::Impl::afterCharacterData(Node* n, const std::string& old) {
    if (n->parent && n->parent->isHtml("style")) newSheet(n->parent);
    queueMutation(u"characterData", n, {}, {}, nullptr, nullptr, nullptr, &old);
}

// ── Mutation records ──

void PageScript::Impl::queueMutation(const char16_t* type, Node* target, const std::vector<Node*>& added, const std::vector<Node*>& removed,
                                     Node* prev, Node* next, const std::string* attr_name, const std::string* old_value) {
    if (registrations.empty()) return;
    const std::u16string kind = type;
    // Who's interested, and whether they want the old value.
    std::vector<std::pair<ObserverState*, bool>> interested;
    for (const Node* n = target; n; n = n->parent) {
        const auto it = registrations.find(n);
        if (it == registrations.end()) continue;
        for (const Registration& r : it->second) {
            if (n != target && !r.subtree) continue;
            bool old = false;
            if (kind == u"attributes") {
                if (!r.attributes) continue;
                if (r.has_filter && std::find(r.attribute_filter.begin(), r.attribute_filter.end(), *attr_name) == r.attribute_filter.end()) continue;
                old = r.attribute_old_value;
            } else if (kind == u"characterData") {
                if (!r.character_data) continue;
                old = r.character_data_old_value;
            } else if (!r.child_list) {
                continue;
            }
            auto found = std::find_if(interested.begin(), interested.end(), [&](const auto& p) { return p.first == r.observer; });
            if (found == interested.end()) interested.emplace_back(r.observer, old);
            else found->second = found->second || old;
        }
    }
    if (interested.empty()) return;
    for (auto& [obs, want_old] : interested) {
        if (obs->records.size() > 100'000) continue;
        Object* rec = rt.newObject();
        const auto set = [&](const char16_t* k, Value v) { rt.put(rec, k, std::move(v), js::kEnumerable | js::kConfigurable); };
        set(u"type", Value::string(kind));
        set(u"target", wrap(target));
        std::vector<Node*> a = added, r = removed;
        set(u"addedNodes", list(a));
        set(u"removedNodes", list(r));
        set(u"previousSibling", wrap(prev));
        set(u"nextSibling", wrap(next));
        set(u"attributeName", attr_name ? str(*attr_name) : Value::null());
        set(u"attributeNamespace", Value::null());
        set(u"oldValue", want_old && old_value ? str(*old_value) : Value::null());
        obs->records.push_back(rec);
    }
    if (mutation_delivery_queued) return;
    mutation_delivery_queued = true;
    // Delivered at the next microtask checkpoint, all records of an observer together.
    Impl* self = this;
    Object* deliver = rt.newFunction(u"", 0, [self](Runtime& rt, const Value&, Args) {
        self->mutation_delivery_queued = false;
        // (Held: a callback may disconnect any of them.)
        const std::vector<std::shared_ptr<ObserverState>> todo = self->observers;
        for (const auto& o : todo) {
            if (o->records.empty()) continue;
            std::vector<Value> recs;
            for (Object* r : o->records) recs.push_back(Value::object(r));
            o->records.clear();
            const Value args[2] = {Value::object(rt.newArray(std::move(recs))), Value::object(o->object)};
            try {
                rt.call(o->object->slots[0], Value::object(o->object), args);
            } catch (const js::Thrown& t) {
                self->uncaught(t.value);
            }
        }
        return Value::undefined();
    });
    rt.enqueueMicrotask(Value::object(deliver));
}

// ── Installing ──

void PageScript::Impl::installDom() {
    Impl* self = this;
    Object* g = rt.global();
    const auto illegal = [&](const char16_t* name, Object* proto, Object* parent_ctor) {
        Object* c = rt.newFunction(name, 0, [](Runtime& rt, const Value&, Args) -> Value { rt.throwError("TypeError", "Illegal constructor"); }, true);
        rt.put(c, u"prototype", Value::object(proto), 0);
        rt.put(proto, PropertyKey(rt.sym_to_string_tag), Value::string(name), js::kConfigurable);
        rt.put(proto, u"constructor", Value::object(c));
        if (parent_ctor) c->prototype = parent_ctor;
        rt.put(g, name, Value::object(c));
        return c;
    };
    const Value element_ctor = rt.get(Value::object(g), u"Element");
    const Value node_ctor = rt.get(Value::object(g), u"Node");

    // HTMLElement and every HTML interface: constructible only by a custom element's
    // class, through super().
    const auto htmlConstruct = [self](Runtime& rt, const Value&, Args) -> Value {
        Object* nt = rt.construct_target;
        if (!nt) rt.throwError("TypeError", "Illegal constructor: use document.createElement");
        const auto by = self->definition_by_ctor.find(nt);
        const CustomDefinition* def = by == self->definition_by_ctor.end() ? nullptr : by->second;
        if (!def) rt.throwError("TypeError", "Illegal constructor: this class isn't a defined custom element");
        const Value pv = rt.get(Value::object(nt), u"prototype");
        Object* proto = pv.isObject() ? pv.asObject() : self->proto_html_element;
        // This definition's construction stack: the innermost element it's upgrading.
        auto mine = std::find_if(self->upgrade_candidates.rbegin(), self->upgrade_candidates.rend(),
                                 [&](const auto& c) { return c.first == def->ctor; });
        if (mine != self->upgrade_candidates.rend()) {
            if (!mine->second) rt.throwError("TypeError", "the custom element was already constructed");
            Node* el = mine->second;
            mine->second = nullptr;   // constructed: a second super() fails
            Object* w = self->wrap(el).asObject();
            w->prototype = proto;
            return Value::object(w);
        }
        Node* n = self->doc.make(NodeType::Element);
        n->name = def->local_name;
        if (def->local_name != def->name) n->attrs.push_back({"is", def->name});
        n->custom_state = 2;
        Object* w = self->wrap(n).asObject();
        w->prototype = proto;
        return Value::object(w);
    };
    const auto htmlCtor = [&](const char16_t* name, Object* proto, Object* parent_ctor) {
        Object* c = rt.newFunction(name, 0, htmlConstruct, true);
        rt.put(c, u"prototype", Value::object(proto), 0);
        rt.put(proto, PropertyKey(rt.sym_to_string_tag), Value::string(name), js::kConfigurable);
        rt.put(proto, u"constructor", Value::object(c));
        if (parent_ctor) c->prototype = parent_ctor;
        rt.put(g, name, Value::object(c));
        return c;
    };
    proto_html_element = rt.newObject(proto_element);
    Object* html_ctor = htmlCtor(u"HTMLElement", proto_html_element, element_ctor.isObject() ? element_ctor.asObject() : nullptr);
    proto_unknown = rt.newObject(proto_html_element);
    htmlCtor(u"HTMLUnknownElement", proto_unknown, html_ctor);
    Object* media = rt.newObject(proto_html_element);
    Object* media_ctor = htmlCtor(u"HTMLMediaElement", media, html_ctor);
    for (const auto& [tag, iface] : kInterfaces) {
        if (interface_protos.count(iface)) continue;
        const std::string n = iface;
        const bool is_media = n == "HTMLAudioElement" || n == "HTMLVideoElement";
        Object* p = rt.newObject(is_media ? media : proto_html_element);
        interface_protos[iface] = p;
        htmlCtor(js::utf16(iface).c_str(), p, is_media ? media_ctor : html_ctor);
    }
    proto_svg_element = rt.newObject(proto_element);
    Object* svg_ctor = illegal(u"SVGElement", proto_svg_element, element_ctor.isObject() ? element_ctor.asObject() : nullptr);
    // SVG's interfaces, each over its parent's (the table lists parents first).
    for (const char* iface : {"SVGGraphicsElement", "SVGGeometryElement", "SVGGradientElement", "SVGTextContentElement"}) {
        const std::string n = iface;
        Object* parent = n == "SVGGraphicsElement" || n == "SVGGradientElement" ? proto_svg_element : interface_protos["SVGGraphicsElement"];
        Object* p = rt.newObject(parent);
        interface_protos[iface] = p;
        illegal(js::utf16(iface).c_str(), p, svg_ctor);
    }
    for (const auto& [tag, iface, parent] : kSvgInterfaces) {
        if (interface_protos.count(iface)) continue;
        Object* p = rt.newObject(parent ? interface_protos[parent] : proto_svg_element);
        interface_protos[iface] = p;
        illegal(js::utf16(iface).c_str(), p, svg_ctor);
    }
    // Comment, DocumentType, DocumentFragment, ShadowRoot.
    proto_comment = rt.newObject(proto_text->prototype ? proto_text->prototype : proto_node);
    illegal(u"Comment", proto_comment, nullptr);
    accessor(proto_comment, u"data", [self](Runtime&, const Value& t, Args) { return str(self->thisNode(t)->data); },
             [self](Runtime& rt, const Value& t, Args a) {
                 self->setText(self->thisNode(t), js::utf8(rt.toStringValue(arg(a, 0))));
                 return Value::undefined();
             });
    // Nodes our HTML parser never makes, but polyfills patch their prototypes.
    illegal(u"CDATASection", rt.newObject(proto_text), nullptr);
    illegal(u"ProcessingInstruction", rt.newObject(proto_text->prototype ? proto_text->prototype : proto_node), nullptr);
    proto_doctype = rt.newObject(proto_node);
    illegal(u"DocumentType", proto_doctype, nullptr);
    accessor(proto_doctype, u"name", [self](Runtime&, const Value& t, Args) { return str(self->thisNode(t)->name); });
    accessor(proto_doctype, u"publicId", [self](Runtime&, const Value& t, Args) { return str(self->thisNode(t)->rare().public_id); });
    accessor(proto_doctype, u"systemId", [self](Runtime&, const Value& t, Args) { return str(self->thisNode(t)->rare().system_id); });
    proto_fragment = rt.newObject(proto_node);
    {
        Object* c = rt.newFunction(u"DocumentFragment", 0, [self](Runtime&, const Value&, Args) {
            return self->wrap(self->doc.make(NodeType::Fragment));
        }, true);
        rt.put(c, u"prototype", Value::object(proto_fragment), 0);
        rt.put(proto_fragment, PropertyKey(rt.sym_to_string_tag), Value::string(u"DocumentFragment"), js::kConfigurable);
        rt.put(proto_fragment, u"constructor", Value::object(c));
        if (node_ctor.isObject()) c->prototype = node_ctor.asObject();
        rt.put(g, u"DocumentFragment", Value::object(c));
    }
    // new Text(data) and new Comment(data): a node of the document's, its data the string
    // (empty when none). (deno.com's Fresh runtime made its island markers with new Text(""),
    // threw, and its headline never faded in.)
    for (const auto& [name, type, proto] : {std::tuple{u"Text", NodeType::Text, proto_text}, std::tuple{u"Comment", NodeType::Comment, proto_comment}}) {
        const NodeType ty = type;
        Object* c = rt.newFunction(name, 0, [self, ty](Runtime& rt, const Value&, Args a) {
            Node* n = self->doc.make(ty);
            if (!a.empty() && !a[0].isUndefined()) n->data = js::utf8(rt.toStringValue(a[0]));
            return self->wrap(n);
        }, true);
        rt.put(c, u"prototype", Value::object(proto), 0);
        rt.put(proto, u"constructor", Value::object(c));
        if (node_ctor.isObject()) c->prototype = node_ctor.asObject();
        rt.put(g, name, Value::object(c));
    }
    method(proto_fragment, u"getElementById", 1, [self](Runtime& rt, const Value& t, Args a) {
        const std::string id = js::utf8(rt.toStringValue(arg(a, 0)));
        std::vector<Node*> todo(self->thisNode(t)->children.rbegin(), self->thisNode(t)->children.rend());
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id && n->isElement()) return self->wrap(n);
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
        return Value::null();
    });
    proto_shadow_root = rt.newObject(proto_fragment);
    illegal(u"ShadowRoot", proto_shadow_root, nullptr);
    accessor(proto_shadow_root, u"host", [self](Runtime&, const Value& t, Args) { return self->wrap(self->thisNode(t)->shadow_host); });
    accessor(proto_shadow_root, u"mode", [self](Runtime&, const Value& t, Args) { return str(self->thisNode(t)->shadow_open ? "open" : "closed"); });
    accessor(proto_shadow_root, u"delegatesFocus", [](Runtime&, const Value&, Args) { return Value::boolean(false); });
    accessor(proto_shadow_root, u"slotAssignment", [](Runtime&, const Value&, Args) { return str("named"); });
    accessor(proto_shadow_root, u"activeElement", [](Runtime&, const Value&, Args) { return Value::null(); });
    accessor(proto_shadow_root, u"innerHTML", [self](Runtime&, const Value& t, Args) { return str(serializeChildren(*self->thisNode(t))); },
             [self](Runtime& rt, const Value& t, Args a) {
                 self->setInnerHtml(self->thisNode(t), js::utf8(rt.toStringValue(arg(a, 0))));
                 return Value::undefined();
             });

    // attachShadow and shadowRoot.
    method(proto_element, u"attachShadow", 1, [self](Runtime& rt, const Value& t, Args a) {
        Node* el = self->thisElement(t);
        static const char* const kHosts[] = {"article", "aside", "blockquote", "body", "div", "footer", "h1", "h2", "h3", "h4", "h5", "h6",
                                             "header", "main", "nav", "p", "section", "span"};
        const bool ok = el->ns == Namespace::Html &&
                        (validCustomName(el->name) || std::any_of(std::begin(kHosts), std::end(kHosts), [&](const char* h) { return el->name == h; }));
        if (!ok) domError(rt, "NotSupportedError", "this element can't have a shadow root");
        if (el->shadow_root) domError(rt, "NotSupportedError", "the element already has a shadow root");
        if (!arg(a, 0).isObject()) rt.throwError("TypeError", "attachShadow needs {mode}");
        const std::string mode = js::utf8(rt.toStringValue(rt.get(arg(a, 0), u"mode")));
        if (mode != "open" && mode != "closed") rt.throwError("TypeError", "a shadow root's mode is open or closed");
        Node* root = self->doc.make(NodeType::Fragment);
        root->shadow_host = el;
        root->shadow_open = mode == "open";
        el->shadow_root = root;
        self->dirty = true;
        return self->wrap(root);
    });
    accessor(proto_element, u"shadowRoot", [self](Runtime&, const Value& t, Args) {
        const Node* el = self->thisElement(t);
        return el->shadow_root && el->shadow_root->shadow_open ? self->wrap(el->shadow_root) : Value::null();
    });
    accessor(proto_element, u"slot", [self](Runtime&, const Value& t, Args) { return str(self->attr(self->thisElement(t), "slot")); },
             [self](Runtime& rt, const Value& t, Args a) {
                 self->setAttr(self->thisElement(t), "slot", js::utf8(rt.toStringValue(arg(a, 0))));
                 return Value::undefined();
             });
    accessor(proto_node, u"assignedSlot", [self](Runtime&, const Value& t, Args) {
        const Node* n = self->thisNode(t);
        if (!n->parent || !n->parent->shadow_root || !n->parent->shadow_root->shadow_open) return Value::null();
        std::vector<Node*> els;
        shadowIncluding(n->parent->shadow_root, els);
        for (Node* s : els) {
            if (!s->isHtml("slot")) continue;
            std::vector<const Node*> assigned;
            assignedNodes(s, assigned);
            if (std::find(assigned.begin(), assigned.end(), n) != assigned.end()) return self->wrap(s);
        }
        return Value::null();
    });
    {
        Object* slot = interface_protos["HTMLSlotElement"];
        accessor(slot, u"name", [self](Runtime&, const Value& t, Args) { return str(self->attr(self->thisElement(t), "name")); },
                 [self](Runtime& rt, const Value& t, Args a) {
                     self->setAttr(self->thisElement(t), "name", js::utf8(rt.toStringValue(arg(a, 0))));
                     return Value::undefined();
                 });
        const auto assigned = [self](bool elements_only) {
            return [self, elements_only](Runtime& rt, const Value& t, Args a) {
                Node* s = self->thisElement(t);
                const bool flatten = arg(a, 0).isObject() && rt.toBoolean(rt.get(arg(a, 0), u"flatten"));
                std::vector<const Node*> got;
                assignedNodes(s, got);
                if (got.empty() && flatten) got.assign(s->children.begin(), s->children.end());
                std::vector<Node*> out;
                for (const Node* n : got)
                    if (!elements_only || n->isElement()) out.push_back(const_cast<Node*>(n));
                return self->list(out);
            };
        };
        method(slot, u"assignedNodes", 0, assigned(false));
        method(slot, u"assignedElements", 0, assigned(true));
        method(slot, u"assign", 0, [](Runtime&, const Value&, Args) { return Value::undefined(); });
    }
    // <template>'s content.
    accessor(interface_protos["HTMLTemplateElement"], u"content", [self](Runtime&, const Value& t, Args) {
        Node* el = self->thisElement(t);
        if (!el->template_content) {
            el->template_content = self->doc.make(NodeType::Fragment);
            el->template_content->template_contents = true;
            el->template_content->template_host = el;
            const std::vector<Node*> kids = el->children;
            for (Node* k : kids) el->template_content->append(k);
        }
        return self->wrap(el->template_content);
    });
    // Popovers ([popover]): shown and hidden, with beforetoggle and toggle; :popover-open
    // matches while it's shown (and the UA style sheet hides it otherwise).
    {
        Object* h = proto_html_element;
        const auto setOpen = [self](Runtime& rt, Node* el, bool open) {
            if (!el->attr("popover") || el->popover_open == open) return;
            if (!self->fire(el, u"beforetoggle", false, open)) return;   // (showing may be called off)
            el->popover_open = open;
            self->dirty = true;   // (which selectors care isn't known to the partial restyles)
            self->fire(el, u"toggle", false, false, [&](Object* e) {
                rt.put(e, u"oldState", Value::string(open ? u"closed" : u"open"), js::kEnumerable | js::kConfigurable);
                rt.put(e, u"newState", Value::string(open ? u"open" : u"closed"), js::kEnumerable | js::kConfigurable);
            });
        };
        method(h, u"showPopover", 0, [self, setOpen](Runtime& rt, const Value& t, Args) {
            Node* el = self->thisElement(t);
            if (!el->attr("popover")) domError(rt, "NotSupportedError", "this element isn't a popover");
            setOpen(rt, el, true);
            return Value::undefined();
        });
        method(h, u"hidePopover", 0, [self, setOpen](Runtime& rt, const Value& t, Args) {
            setOpen(rt, self->thisElement(t), false);
            return Value::undefined();
        });
        method(h, u"togglePopover", 1, [self, setOpen](Runtime& rt, const Value& t, Args a) {
            Node* el = self->thisElement(t);
            if (!el->attr("popover")) domError(rt, "NotSupportedError", "this element isn't a popover");
            const Value force = arg(a, 0);
            const bool open = force.isBoolean() ? force.asBoolean() : (force.isObject() ? rt.toBoolean(rt.get(force, u"force")) || !el->popover_open : !el->popover_open);
            setOpen(rt, el, open);
            return Value::boolean(el->popover_open);
        });
        accessor(h, u"popover",
                 [self](Runtime&, const Value& t, Args) {
                     const std::string* v = self->thisElement(t)->attr("popover");
                     if (!v) return Value::null();
                     return str(*v == "manual" ? "manual" : *v == "hint" ? "hint" : "auto");
                 },
                 [self](Runtime& rt, const Value& t, Args a) {
                     if (arg(a, 0).isNull()) self->removeAttr(self->thisElement(t), "popover");
                     else self->setAttr(self->thisElement(t), "popover", js::utf8(*rt.toString(arg(a, 0))));
                     return Value::undefined();
                 });
    }
    // <dialog>.
    {
        Object* d = interface_protos["HTMLDialogElement"];
        accessor(d, u"open", [self](Runtime&, const Value& t, Args) { return Value::boolean(self->thisElement(t)->attr("open") != nullptr); },
                 [self](Runtime& rt, const Value& t, Args a) {
                     Node* el = self->thisElement(t);
                     if (rt.toBoolean(arg(a, 0))) self->setAttr(el, "open", "");
                     else {
                         el->dialog_modal = false;
                         self->removeAttr(el, "open");
                     }
                     return Value::undefined();
                 });
        rt.put(d, u"returnValue", str(""), js::kWritable | js::kConfigurable | js::kEnumerable);
        method(d, u"show", 0, [self](Runtime&, const Value& t, Args) {
            self->setAttr(self->thisElement(t), "open", "");
            return Value::undefined();
        });
        method(d, u"showModal", 0, [self](Runtime& rt, const Value& t, Args) {
            Node* el = self->thisElement(t);
            if (el->attr("open") && !el->dialog_modal) domError(rt, "InvalidStateError", "The dialog is already open as a non-modal dialog.");
            if (!self->inDocument(el)) domError(rt, "InvalidStateError", "The dialog isn't in a document.");
            el->dialog_modal = true;
            self->setAttr(el, "open", "");
            self->dirty = true;
            if (self->host.focus && self->host.forms) {
                std::erase_if(self->dialogs_from, [&](const auto& e) { return e.first == el; });
                if (self->dialogs_from.size() < 100) self->dialogs_from.emplace_back(el, self->host.forms->focused);
                Node* to = self->firstToFocus(el, true);
                if (!to) to = self->firstToFocus(el, false);
                if (to) self->host.focus(to);
                else if (self->host.blur && self->host.forms->focused) self->host.blur(self->host.forms->focused);   // (not typed into behind it)
            }
            return Value::undefined();
        });
        method(d, u"close", 1, [self](Runtime& rt, const Value& t, Args a) {
            Node* el = self->thisElement(t);
            if (!el->attr("open")) return Value::undefined();
            if (!arg(a, 0).isUndefined()) rt.put(t.asObject(), u"returnValue", Value::string(rt.toString(arg(a, 0))), js::kWritable | js::kConfigurable | js::kEnumerable);
            el->dialog_modal = false;
            self->removeAttr(el, "open");
            // The keyboard back to what had it before, if it's in there still.
            for (auto it = self->dialogs_from.begin(); it != self->dialogs_from.end(); ++it)
                if (it->first == el) {
                    const Node* from = it->second;
                    self->dialogs_from.erase(it);
                    const Node* now = self->host.forms ? self->host.forms->focused : nullptr;
                    if (now && !isOrHolds(el, now)) break;
                    if (from && self->host.focus && self->connected(from)) self->host.focus(from);
                    else if (now && self->host.blur) self->host.blur(now);
                    break;
                }
            self->fire(el, u"close", false, false);
            return Value::undefined();
        });
    }
    // Form controls' members belong to the controls, not to every element: on Element
    // they'd be in the way of a custom element's own (Lit's `options`, a `type`, a `form`).
    {
        const std::pair<const char16_t*, std::vector<const char*>> owners[] = {
            {u"value", {"HTMLInputElement", "HTMLSelectElement", "HTMLTextAreaElement", "HTMLOptionElement", "HTMLButtonElement",
                        "HTMLDataElement", "HTMLOutputElement", "HTMLParamElement", "HTMLMeterElement", "HTMLProgressElement"}},
            {u"checked", {"HTMLInputElement"}},
            {u"selectedIndex", {"HTMLSelectElement"}},
            {u"options", {"HTMLSelectElement", "HTMLDataListElement"}},
            {u"type", {"HTMLInputElement", "HTMLButtonElement", "HTMLSelectElement", "HTMLTextAreaElement", "HTMLScriptElement",
                       "HTMLLinkElement", "HTMLStyleElement", "HTMLOListElement", "HTMLSourceElement", "HTMLEmbedElement",
                       "HTMLObjectElement", "HTMLOutputElement", "HTMLAnchorElement", "HTMLFieldSetElement"}},
            {u"form", {"HTMLInputElement", "HTMLSelectElement", "HTMLTextAreaElement", "HTMLButtonElement", "HTMLFieldSetElement",
                       "HTMLOutputElement", "HTMLObjectElement", "HTMLLabelElement", "HTMLLegendElement", "HTMLOptionElement"}},
            {u"elements", {"HTMLFormElement", "HTMLFieldSetElement"}},
            {u"submit", {"HTMLFormElement"}},
            {u"requestSubmit", {"HTMLFormElement"}},
            {u"reset", {"HTMLFormElement"}},
            // Reflected attributes, on the elements they belong to only: a custom element's
            // own `media` or `sizes` must stay its own.
            {u"name", {"HTMLAnchorElement", "HTMLButtonElement", "HTMLFieldSetElement", "HTMLFormElement", "HTMLIFrameElement", "HTMLImageElement",
                       "HTMLInputElement", "HTMLMapElement", "HTMLMetaElement", "HTMLObjectElement", "HTMLOutputElement", "HTMLParamElement",
                       "HTMLSelectElement", "HTMLSlotElement", "HTMLTextAreaElement", "HTMLEmbedElement"}},
            {u"placeholder", {"HTMLInputElement", "HTMLTextAreaElement"}},
            {u"alt", {"HTMLImageElement", "HTMLInputElement", "HTMLAreaElement"}},
            {u"rel", {"HTMLAnchorElement", "HTMLAreaElement", "HTMLLinkElement", "HTMLFormElement"}},
            {u"target", {"HTMLAnchorElement", "HTMLAreaElement", "HTMLBaseElement", "HTMLFormElement"}},
            {u"hreflang", {"HTMLAnchorElement", "HTMLAreaElement", "HTMLLinkElement"}},
            {u"media", {"HTMLLinkElement", "HTMLStyleElement", "HTMLSourceElement", "HTMLMetaElement"}},
            {u"content", {"HTMLMetaElement"}},   // LinkedIn reads meta[name=...].content
            {u"httpEquiv", {"HTMLMetaElement"}},
            {u"dateTime", {"HTMLTimeElement", "HTMLModElement"}},   // arstechnica.com's times: new Date(el.dateTime)
            {u"cite", {"HTMLQuoteElement", "HTMLModElement"}},
            {u"noModule", {"HTMLScriptElement"}},
            {u"async", {"HTMLScriptElement"}},
            {u"defer", {"HTMLScriptElement"}},
            {u"download", {"HTMLAnchorElement", "HTMLAreaElement"}},
            {u"ping", {"HTMLAnchorElement", "HTMLAreaElement"}},
            {u"integrity", {"HTMLLinkElement", "HTMLScriptElement"}},
            {u"as", {"HTMLLinkElement"}},
            {u"sizes", {"HTMLLinkElement", "HTMLImageElement", "HTMLSourceElement"}},
            {u"srcset", {"HTMLImageElement", "HTMLSourceElement"}},
            {u"charset", {"HTMLScriptElement"}},
            {u"accept", {"HTMLInputElement"}},
            {u"autocomplete", {"HTMLInputElement", "HTMLFormElement", "HTMLSelectElement", "HTMLTextAreaElement"}},
            {u"pattern", {"HTMLInputElement"}},
            {u"wrap", {"HTMLTextAreaElement"}},
            {u"headers", {"HTMLTableCellElement"}},
            {u"scope", {"HTMLTableCellElement"}},
            {u"abbr", {"HTMLTableCellElement"}},
            {u"referrerPolicy", {"HTMLAnchorElement", "HTMLAreaElement", "HTMLImageElement", "HTMLIFrameElement", "HTMLLinkElement", "HTMLScriptElement"}},
            {u"decoding", {"HTMLImageElement"}},
            {u"loading", {"HTMLImageElement", "HTMLIFrameElement"}},
            {u"fetchPriority", {"HTMLImageElement", "HTMLLinkElement", "HTMLScriptElement"}},
            {u"crossOrigin", {"HTMLImageElement", "HTMLLinkElement", "HTMLScriptElement", "HTMLAudioElement", "HTMLVideoElement"}},
        };
        for (const auto& [name, ifaces] : owners) {
            const js::Property* own = proto_element->own(PropertyKey(name));
            if (!own) continue;
            const js::Property kept = *own;
            for (const char* iface : ifaces)
                if (Object* proto = interface_protos[iface]; proto && !proto->own(PropertyKey(name))) proto->define(PropertyKey(name), kept);
            proto_element->remove(PropertyKey(name));
        }
    }
    // ParentNode's members belong to elements, documents and fragments, not to every
    // node: pages tell text from elements by asking for querySelectorAll (Reddit does).
    for (const char16_t* name : {u"children", u"childElementCount", u"firstElementChild", u"lastElementChild", u"append",
                                 u"prepend", u"replaceChildren", u"querySelector", u"querySelectorAll",
                                 u"getElementsByTagName", u"getElementsByTagNameNS", u"getElementsByClassName"}) {
        const js::Property* own = proto_node->own(PropertyKey(name));
        if (!own) continue;
        const js::Property kept = *own;
        const bool fragments_too = std::u16string_view(name).substr(0, 10) != u"getElement";
        for (Object* proto : {proto_element, proto_document, fragments_too ? proto_fragment : nullptr})
            if (proto && !proto->own(PropertyKey(name))) proto->define(PropertyKey(name), kept);
        proto_node->remove(PropertyKey(name));
    }
    // <details>'s open.
    accessor(interface_protos["HTMLDetailsElement"], u"open", [self](Runtime&, const Value& t, Args) { return Value::boolean(self->thisElement(t)->attr("open") != nullptr); },
             [self](Runtime& rt, const Value& t, Args a) {
                 if (rt.toBoolean(arg(a, 0))) self->setAttr(self->thisElement(t), "open", "");
                 else self->removeAttr(self->thisElement(t), "open");
                 return Value::undefined();
             });
    // Media, canvas and images: as far as a page needs them not to fail.
    // (The rest of HTMLMediaElement is the prelude's, on these.)
    // __xwebMedia(element, op, value): asks the browser; false if there's none to ask.
    // Full screen (the prelude's): ("ask"), ("leave"), ("show", element or null) and
    // ("tell", element or null for the document, event). The pointer held: ("lock"), ("unlock")
    // and ("lockTo", element or null).
    method(rt.global(), u"__xwebFull", 3, [self](Runtime& rt, const Value&, Args a) {
        const std::string what = js::utf8(rt.toStringValue(arg(a, 0)));
        if (what == "ask" || what == "leave") return Value::boolean(self->host.full_screen && self->host.full_screen(what == "ask"));
        if (what == "may") return Value::boolean(static_cast<bool>(self->host.full_screen));
        if (what == "lock" || what == "unlock") return Value::boolean(self->host.pointer_lock && self->host.pointer_lock(what == "lock"));
        if (what == "lockTo") {
            self->pointer.locked = arg(a, 1).isObject() ? self->thisElement(arg(a, 1)) : nullptr;
            return Value::undefined();
        }
        if (what == "tell") {
            self->fire(arg(a, 1).isNull() ? self->doc.root() : self->thisElement(arg(a, 1)), *rt.toString(arg(a, 2)), true, false);
            return Value::undefined();
        }
        for (Node* n : self->full) n->full_screen = 0;
        self->full.clear();
        if (arg(a, 1).isObject())
            for (Node* n = self->thisElement(arg(a, 1)); n; n = n->parent ? n->parent : n->shadow_host) {
                if (!n->isElement()) continue;
                n->full_screen = self->full.empty() ? 1 : 2;
                self->full.push_back(n);
            }
        self->dirty = true;   // (as a popover's)
        return Value::undefined();
    });
    method(rt.global(), u"__xwebMedia", 3, [self](Runtime& rt, const Value&, Args a) {
        if (!self->host.media_control || !arg(a, 0).isObject()) return Value::boolean(false);
        const Node* n = self->thisElement(arg(a, 0));
        self->host.media_control(n, js::utf8(rt.toStringValue(arg(a, 1))), rt.toNumber(arg(a, 2)));
        return Value::boolean(true);
    });
    // __xwebCamera(on): the camera asked for (false: a page can't have one here), or let go of.
    method(rt.global(), u"__xwebCamera", 1, [self](Runtime&, const Value&, Args a) {
        const bool on = arg(a, 0).isBoolean() && arg(a, 0).asBoolean();
        const auto& ask = on ? self->host.camera_open : self->host.camera_close;
        if (ask) ask();
        return Value::boolean(static_cast<bool>(ask));
    });
    // __xwebMse(op, ...): Media Source Extensions' native side, for the prelude.
    //   "supports", type -> bool              "create" -> a MediaSource's number
    //   "add", source, type -> a SourceBuffer's number
    //   "url", source, url                     "revoke", url
    //   "bind", source, element                "unbind", source, element
    //   "append", buffer, bytes, offset, sequence -> false if they aren't fragmented MP4
    //   "offset", buffer -> its timestampOffset now
    //   "buffered", buffer -> [start, end, start, end...]
    //   "remove", buffer, start, end           "end", source
    //   "drop", source, buffer (removeSourceBuffer: a player reading it has its end)
    //   "protection", buffer -> [pssh boxes, key IDs one after another] if some came since asked
    //   "keys", 0, element, bytes: the keys it has for protected media, 32 bytes each (ID, key)
    method(rt.global(), u"__xwebMse", 4, [self](Runtime& rt, const Value&, Args a) -> Value {
        const std::string op = js::utf8(rt.toStringValue(arg(a, 0)));
        const double number = rt.toNumber(arg(a, 1));
        const int id = number >= 0 && number < 1e9 ? static_cast<int>(number) : 0;
        const auto buffer = [&]() -> std::shared_ptr<MediaStream> {
            const auto it = self->media_buffers.find(id);
            return it == self->media_buffers.end() ? nullptr : it->second;
        };
        if (op == "supports") return Value::boolean(mediaSourceSupports(js::utf8(rt.toStringValue(arg(a, 1)))));
        if (op == "create") {
            const int n = ++self->media_next;
            self->media_sources[n] = std::make_shared<MediaSourceStreams>();
            return Value::number(n);
        }
        if (op == "add") {
            const auto it = self->media_sources.find(id);
            if (it == self->media_sources.end()) return Value::null();
            auto stream = std::make_shared<MediaStream>(js::utf8(rt.toStringValue(arg(a, 2))));
            {
                std::lock_guard<std::mutex> lock(it->second->mu);
                it->second->buffers.push_back(stream);
            }
            const int n = ++self->media_next;
            self->media_buffers[n] = std::move(stream);
            return Value::number(n);
        }
        if (op == "drop") {
            const auto b = self->media_buffers.find(static_cast<int>(rt.toNumber(arg(a, 2))));
            if (b == self->media_buffers.end()) return Value::undefined();
            if (const auto it = self->media_sources.find(id); it != self->media_sources.end()) {
                std::lock_guard<std::mutex> lock(it->second->mu);
                std::erase(it->second->buffers, b->second);
            }
            b->second->end();
            self->media_buffers.erase(b);
            return Value::undefined();
        }
        if (op == "url") {
            if (const auto it = self->media_sources.find(id); it != self->media_sources.end())
                if (self->media_source_urls.size() < 1000) self->media_source_urls[js::utf8(rt.toStringValue(arg(a, 2)))] = it->second;
            return Value::undefined();
        }
        if (op == "bind" || op == "unbind") {
            const Node* el = arg(a, 2).isObject() ? self->thisElement(arg(a, 2)) : nullptr;
            if (!el) return Value::undefined();
            if (op == "unbind") self->media_source_elements.erase(el);
            else if (const auto it = self->media_sources.find(id); it != self->media_sources.end() && self->media_source_elements.size() < 1000)
                self->media_source_elements[el] = it->second;
            return Value::undefined();
        }
        if (op == "revoke") {
            self->media_source_urls.erase(js::utf8(rt.toStringValue(arg(a, 1))));
            return Value::undefined();
        }
        if (op == "append") {
            std::string bytes;
            const auto b = buffer();
            if (!b || !rt.bufferBytes(arg(a, 2), bytes)) return Value::boolean(false);
            return Value::boolean(b->append(bytes, a.size() > 3 ? rt.toNumber(arg(a, 3)) : 0, a.size() > 4 && rt.toBoolean(arg(a, 4))));
        }
        if (op == "protection") {
            const auto b = buffer();
            const auto now = b ? b->takeProtection() : std::nullopt;
            if (!now) return Value::null();
            std::string ids;
            for (const MediaKeyId& id : now->ids) ids.append(reinterpret_cast<const char*>(id.data()), id.size());
            const std::vector<Value> out{Value::object(rt.newArrayBuffer(now->pssh)), Value::object(rt.newArrayBuffer(ids))};
            return Value::object(rt.newArray(out));
        }
        if (op == "keys") {
            const Node* el = arg(a, 2).isObject() ? self->thisElement(arg(a, 2)) : nullptr;
            std::string bytes;
            if (!el || !rt.bufferBytes(arg(a, 3), bytes)) return Value::undefined();
            if (bytes.size() < sizeof(MediaKey)) {
                self->media_keys.erase(el);
                return Value::undefined();
            }
            if (self->media_keys.size() >= 1000 && !self->media_keys.count(el)) return Value::undefined();
            std::vector<MediaKey>& keys = self->media_keys[el];
            keys.clear();
            for (size_t at = 0; at + sizeof(MediaKey) <= bytes.size(); at += sizeof(MediaKey)) {
                MediaKey& k = keys.emplace_back();
                std::memcpy(k.id.data(), bytes.data() + at, k.id.size());
                std::memcpy(k.key.data(), bytes.data() + at + k.id.size(), k.key.size());
            }
            return Value::undefined();
        }
        if (op == "offset") {
            const auto b = buffer();
            return Value::number(b ? b->offset() : 0);
        }
        if (op == "buffered") {
            std::vector<Value> out;
            if (const auto b = buffer())
                for (const auto& [s, e] : b->buffered()) {
                    out.push_back(Value::number(s));
                    out.push_back(Value::number(e));
                }
            return Value::object(rt.newArray(out));
        }
        if (op == "remove") {
            if (const auto b = buffer()) b->remove(rt.toNumber(arg(a, 2)), rt.toNumber(arg(a, 3)));
            return Value::undefined();
        }
        if (op == "end") {
            if (const auto it = self->media_sources.find(id); it != self->media_sources.end()) {
                std::lock_guard<std::mutex> lock(it->second->mu);
                for (const auto& b : it->second->buffers) b->end();
            }
            return Value::undefined();
        }
        return Value::undefined();
    });
    // __xwebMediaState(element): [loaded, ended, duration, time, width, height], or null.
    method(rt.global(), u"__xwebMediaState", 1, [self](Runtime& rt, const Value&, Args a) {
        if (!self->host.media_state || !arg(a, 0).isObject()) return Value::null();
        const auto st = self->host.media_state(self->thisElement(arg(a, 0)));
        if (!st) return Value::null();
        return Value::object(rt.newArray({Value::boolean(st->loaded), Value::boolean(st->ended), Value::number(st->duration), Value::number(st->time),
                                          Value::number(st->width), Value::number(st->height)}));
    });
    {
        Object* canvas = interface_protos["HTMLCanvasElement"];
        method(canvas, u"getContext", 1, [](Runtime&, const Value&, Args) { return Value::null(); });
        method(canvas, u"toDataURL", 0, [](Runtime&, const Value&, Args) { return str("data:,"); });
        Object* img = interface_protos["HTMLImageElement"];
        // What the page's loader says of the image, by the URL it's showing.
        const auto state = [self](const Value& t) {
            const std::optional<std::string> v = imageSourceOf(self->thisElement(t), {self->host.viewport_w, self->host.viewport_h});
            if (!v || !self->host.image_state) return PageScript::Host::ImageState{true, false, 0, 0};
            return self->host.image_state(resolveUrl(self->host.base, *v));
        };
        accessor(img, u"complete", [state](Runtime&, const Value& t, Args) { return Value::boolean(state(t).done); });
        accessor(img, u"naturalWidth", [state](Runtime&, const Value& t, Args) { return Value::number(state(t).width); });
        accessor(img, u"naturalHeight", [state](Runtime&, const Value& t, Args) { return Value::number(state(t).height); });
        // width and height: as drawn when it's in the page, else its attribute, else its
        // own size (OpenLayers draws a tile with drawImage(img, 0, 0, img.width, ...)).
        for (const bool horizontal : {true, false}) {
            const char* name = horizontal ? "width" : "height";
            accessor(img, horizontal ? u"width" : u"height", [self, state, horizontal, name](Runtime&, const Value& t, Args) {
                Node* n = self->thisElement(t);
                if (self->inDocument(n) && self->host.rect)
                    if (const auto r = self->host.rect(n); r && (horizontal ? r->w : r->h) > 0) return Value::number(std::round(horizontal ? r->w : r->h));
                if (const std::string* v = n->attr(name)) {
                    char* end = nullptr;
                    const long x = std::strtol(v->c_str(), &end, 10);
                    if (end != v->c_str() && x >= 0) return Value::number(static_cast<double>(x));
                }
                const auto st = state(t);
                return Value::number(horizontal ? st.width : st.height);
            }, [self, name](Runtime& rt, const Value& t, Args v) {
                self->setAttr(self->thisElement(t), name, std::to_string(static_cast<long long>(std::max(0.0, rt.toIntegerOrInfinity(arg(v, 0))))));
                return Value::undefined();
            });
        }
        accessor(img, u"currentSrc", [self](Runtime&, const Value& t, Args) {
            const std::optional<std::string> v = imageSourceOf(self->thisElement(t), {self->host.viewport_w, self->host.viewport_h});
            return str(v ? resolveUrl(self->host.base, *v) : std::string{});
        });
        method(img, u"decode", 0, [](Runtime& rt, const Value&, Args) {
            Object* p = rt.newPromise();
            rt.resolvePromise(p, Value::undefined());
            return Value::object(p);
        });
        accessor(interface_protos["HTMLIFrameElement"], u"contentWindow", [](Runtime&, const Value&, Args) { return Value::null(); });
        accessor(interface_protos["HTMLIFrameElement"], u"contentDocument", [](Runtime&, const Value&, Args) { return Value::null(); });
    }

    // Small parts pages expect everywhere.
    method(proto_element, u"hasAttributes", 0, [self](Runtime&, const Value& t, Args) { return Value::boolean(!self->thisElement(t)->attrs.empty()); });
    method(proto_document, u"importNode", 1, [self](Runtime& rt, const Value&, Args a) {
        Node* n = self->node(arg(a, 0));
        if (!n || n->type == NodeType::Document) domError(rt, "NotSupportedError", "that node can't be imported");
        Node* made = self->clone(n, rt.toBoolean(arg(a, 1)));
        self->upgradeMade(made);
        return self->wrap(made);
    });
    method(proto_document, u"adoptNode", 1, [self](Runtime& rt, const Value&, Args a) {
        Node* n = self->node(arg(a, 0));
        if (!n || n->type == NodeType::Document) domError(rt, "NotSupportedError", "that node can't be adopted");
        self->detach(n);
        return arg(a, 0);
    });
    {
        Object* css = rt.newObject();
        rt.put(css, PropertyKey(rt.sym_to_string_tag), str("CSS"), js::kConfigurable);
        method(css, u"supports", 1, [](Runtime& rt, const Value&, Args a) {
            std::string cond = js::utf8(rt.toStringValue(arg(a, 0)));
            if (a.size() > 1 && !scriptMaySet(cond, js::utf8(rt.toStringValue(a[1])), false)) return Value::boolean(false);
            if (a.size() > 1) cond = "(" + cond + ": " + js::utf8(rt.toStringValue(a[1])) + ")";
            else if (cond.find('(') == std::string::npos) cond = "(" + cond + ")";
            return Value::boolean(css::supportsCondition(cond));
        });
        method(css, u"escape", 1, [](Runtime& rt, const Value&, Args a) {
            const std::u16string s = rt.toStringValue(arg(a, 0));
            std::u16string out;
            for (size_t i = 0; i < s.size(); ++i) {
                const char16_t c = s[i];
                const auto hex = [&](char16_t ch) {
                    static const char* d = "0123456789abcdef";
                    std::u16string h;
                    for (uint32_t v = ch; v; v >>= 4) h.insert(h.begin(), static_cast<char16_t>(d[v & 15]));
                    out += u"\\" + (h.empty() ? std::u16string(u"0") : h) + u" ";
                };
                if (c == 0) out += u"\uFFFD";
                else if ((c >= 1 && c <= 0x1F) || c == 0x7F || (i == 0 && c >= u'0' && c <= u'9') || (i == 1 && c >= u'0' && c <= u'9' && s[0] == u'-')) hex(c);
                else if (i == 0 && c == u'-' && s.size() == 1) out += u"\\-";
                else if (c >= 0x80 || c == u'-' || c == u'_' || (c >= u'0' && c <= u'9') || (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z')) out += c;
                else { out += u'\\'; out += c; }
            }
            return Value::string(out);
        });
        rt.put(g, u"CSS", Value::object(css));
    }
    {
        const Value nav = rt.get(Value::object(g), u"navigator");
        if (nav.isObject())
            method(nav.asObject(), u"sendBeacon", 2, [](Runtime& rt, const Value&, Args a) {
                // Sent as a fetch POST that nobody waits for.
                const Value fetch = rt.get(Value::object(rt.global()), u"fetch");
                if (!rt.isCallable(fetch)) return Value::boolean(false);
                Object* init = rt.newObject();
                rt.put(init, u"method", str("POST"), js::kDefaultFlags);
                if (a.size() > 1) rt.put(init, u"body", a[1], js::kDefaultFlags);
                const Value args[2] = {arg(a, 0), Value::object(init)};
                const Value p = rt.call(fetch, Value::undefined(), args);
                if (p.isObject()) p.asObject()->promise_handled = true;
                return Value::boolean(true);
            });
    }

    // __xwebSubtle(op, name, key, data, iv, additional, tagBits): crypto.subtle's
    // arithmetic (the prelude has the rest): an ArrayBuffer, or null when it can't be done.
    //   ('digest', hash, _, data) | ('encrypt'|'decrypt', AES-*, key, data, iv, additional, tagBits)
    //   | ('hmac', hash, key, data)
    //   | ('ec-generate'|'ec-point'|'ec-from-spki'|'ec-to-spki'|'ec-public', curve, _, data)
    //   | ('ec-from-pkcs8', curve, _, der) | ('ec-to-pkcs8', curve, _, private scalar)
    //   | ('ecdh', curve, private scalar, peer's point)
    //   | ('ecdsa-sign', curve, private scalar, data, _, _, hash)
    //   | ('ecdsa-verify', curve, public point, data, signature, _, hash): empty when it's good
    //   | ('pbkdf2', hash, password, salt, _, _, rounds, length) | ('hkdf', hash, secret, salt, info, _, _, length)
    //   | ('rsa-numbers'|'rsa-key', 'private'|'public', _, der|numbers) | ('rsa-generate', _, _, exponent, _, _, bits)
    //   | ('rsa-encrypt'|'rsa-decrypt', hash, der, data, label) | ('rsa-sign', hash, der, data, _, _, salt)
    //   | ('rsa-verify', hash, der, data, signature, _, salt): empty when it's good
    method(rt.global(), u"__xwebSubtle", 8, [](Runtime& rt, const Value&, Args a) {
        const std::string op = js::utf8(rt.toStringValue(arg(a, 0)));
        const std::string name = js::utf8(rt.toStringValue(arg(a, 1)));
        std::string key, data, iv, additional;
        if (!arg(a, 2).isNullish()) (void)rt.bufferBytes(arg(a, 2), key);
        if (!rt.bufferBytes(arg(a, 3), data)) return Value::null();
        if (!arg(a, 4).isNullish()) (void)rt.bufferBytes(arg(a, 4), iv);
        if (!arg(a, 5).isNullish()) (void)rt.bufferBytes(arg(a, 5), additional);
        std::optional<std::string> out;
        if (op == "digest") out = web_crypto::digest(name, data);
        else if (op == "hmac") out = web_crypto::hmac(name, key, data);
        else if (op == "encrypt" || op == "decrypt") {
            const double bits = arg(a, 6).isUndefined() ? 128 : rt.toNumber(arg(a, 6));
            out = web_crypto::aes(op == "encrypt", name, key, iv, data, additional, bits > 0 && bits <= 128 ? static_cast<unsigned>(bits) : 0);
        } else if (op == "ec-generate") out = web_crypto::ecGenerate(name);
        else if (op == "ec-point") out = web_crypto::ecPoint(name, data);
        else if (op == "ec-from-spki") out = web_crypto::ecFromSpki(name, data);
        else if (op == "ec-to-spki") out = web_crypto::ecToSpki(name, data);
        else if (op == "ec-public") out = web_crypto::ecPublicOf(name, data);
        else if (op == "ec-from-pkcs8") out = web_crypto::ecFromPkcs8(name, data);
        else if (op == "ec-to-pkcs8") out = web_crypto::ecToPkcs8(name, data);
        else if (op == "ecdh") out = web_crypto::ecdh(name, key, data);
        else if (op == "ecdsa-sign") out = web_crypto::ecdsaSign(name, js::utf8(rt.toStringValue(arg(a, 6))), key, data);
        else if (op == "ecdsa-verify") {
            if (web_crypto::ecdsaVerify(name, js::utf8(rt.toStringValue(arg(a, 6))), key, iv, data)) out = "";
        } else if (op == "pbkdf2") out = web_crypto::pbkdf2(name, key, data, rt.toNumber(arg(a, 6)), rt.toNumber(arg(a, 7)));
        else if (op == "hkdf") out = web_crypto::hkdf(name, key, data, iv, rt.toNumber(arg(a, 7)));
        else if (op == "rsa-numbers") out = web_crypto::rsaNumbers(name == "private", data);
        else if (op == "rsa-key") out = web_crypto::rsaKey(name == "private", data);
        else if (op == "rsa-generate") out = web_crypto::rsaGenerate(rt.toNumber(arg(a, 6)), data);
        else if (op == "rsa-encrypt" || op == "rsa-decrypt") out = web_crypto::rsaOaep(op == "rsa-encrypt", name, key, iv, data);
        else if (op == "rsa-sign") out = web_crypto::rsaSign(name, key, rt.toNumber(arg(a, 6)), data);
        else if (op == "rsa-verify" && web_crypto::rsaVerify(name, key, rt.toNumber(arg(a, 6)), iv, data)) out = "";
        if (!out) return Value::null();
        return Value::object(rt.newArrayBuffer(*out));
    });

    // __xwebCapture(element, take): the pointer's events to this element from the next on, or
    // no longer; without `take`, whether it has them. (Only while a button's held.)
    method(rt.global(), u"__xwebCapture", 2, [self](Runtime& rt, const Value&, Args a) {
        Node* el = self->thisElement(arg(a, 0));
        auto& p = self->pointer;
        if (arg(a, 1).isUndefined()) return Value::boolean(p.wanted == el);
        if (rt.toBoolean(arg(a, 1))) {
            if (!self->connected(el)) return Value::boolean(false);
            if (p.buttons) p.wanted = el;
        } else if (p.wanted == el) {
            p.wanted = nullptr;
        }
        return Value::boolean(true);
    });

    // __xwebZip(format, unpack): what CompressionStream and DecompressionStream work by, or
    // null for a format there isn't. A function (bytes or undefined, last) for the next piece
    // of what comes out: an ArrayBuffer, empty when it wants more; null when they're no such
    // data (the last of them missing, or something after them, too).
    method(rt.global(), u"__xwebZip", 2, [](Runtime& rt, const Value&, Args a) {
        struct Zip {
            z_stream z{};
            std::string in;
            bool unpack = false, ended = false, bad = false;
            ~Zip() { unpack ? inflateEnd(&z) : deflateEnd(&z); }
        };
        const std::string format = js::utf8(rt.toStringValue(arg(a, 0)));
        const int bits = format == "gzip" ? 15 + 16 : format == "deflate" ? 15 : format == "deflate-raw" ? -15 : 0;
        if (!bits) return Value::null();
        auto zip = std::make_shared<Zip>();
        zip->unpack = rt.toBoolean(arg(a, 1));
        if ((zip->unpack ? inflateInit2(&zip->z, bits) : deflateInit2(&zip->z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, bits, 8, Z_DEFAULT_STRATEGY)) != Z_OK) return Value::null();
        return Value::object(rt.newFunction(u"", 2, [zip](Runtime& rt, const Value&, Args a) {
            Zip& s = *zip;
            if (!arg(a, 0).isUndefined()) {
                std::string more;
                if (!rt.bufferBytes(arg(a, 0), more)) return Value::null();
                if (s.ended && !more.empty()) s.bad = true;
                s.in.erase(0, s.in.size() - s.z.avail_in);   // (what's left of the last)
                s.in += more;
                s.z.next_in = reinterpret_cast<Bytef*>(s.in.data());
                s.z.avail_in = static_cast<uInt>(std::min<size_t>(s.in.size(), UINT32_MAX));
                if (s.z.avail_in != s.in.size()) s.bad = true;
            }
            if (s.bad) return Value::null();
            const bool last = rt.toBoolean(arg(a, 1));
            std::string out;
            if (!s.ended) {
                out.resize(256 * 1024);
                s.z.next_out = reinterpret_cast<Bytef*>(out.data());
                s.z.avail_out = static_cast<uInt>(out.size());
                const int r = s.unpack ? inflate(&s.z, Z_NO_FLUSH) : deflate(&s.z, last ? Z_FINISH : Z_NO_FLUSH);
                out.resize(out.size() - s.z.avail_out);
                s.ended = r == Z_STREAM_END;
                if ((r != Z_OK && r != Z_STREAM_END && r != Z_BUF_ERROR) || (s.ended && s.z.avail_in)) s.bad = true;
            }
            if (last && out.empty() && !s.ended) s.bad = true;
            if (s.bad && out.empty()) return Value::null();   // (what was good first, then the news)
            return Value::object(rt.newArrayBuffer(out));
        }));
    });

    // crypto: random values from the system (arc4random, which the sandbox allows).
    {
        Object* crypto = rt.newObject();
        rt.put(crypto, PropertyKey(rt.sym_to_string_tag), str("Crypto"), js::kConfigurable);
        method(crypto, u"getRandomValues", 1, [](Runtime& rt, const Value&, Args a) {
            const Value v = arg(a, 0);
            std::string probe;
            if (!v.isObject() || v.asObject()->cls != js::ObjectClass::TypedArray || !rt.bufferBytes(v, probe))
                rt.throwError("TypeError", "getRandomValues needs an integer typed array");
            if (probe.size() > 65536) domError(rt, "QuotaExceededError", "getRandomValues takes at most 65536 bytes");
            Object* ta = v.asObject();
            uint8_t* p = ta->target->rare().buffer->bytes.data() + ta->rare().view_offset;
            arc4random_buf(p, probe.size());
            return v;
        });
        method(crypto, u"randomUUID", 0, [](Runtime&, const Value&, Args) {
            uint8_t b[16];
            arc4random_buf(b, sizeof b);
            b[6] = static_cast<uint8_t>((b[6] & 0x0F) | 0x40);
            b[8] = static_cast<uint8_t>((b[8] & 0x3F) | 0x80);
            static const char* hex = "0123456789abcdef";
            std::string out;
            for (int i = 0; i < 16; ++i) {
                if (i == 4 || i == 6 || i == 8 || i == 10) out += '-';
                out += hex[b[i] >> 4];
                out += hex[b[i] & 15];
            }
            return str(out);
        });
        rt.put(g, u"crypto", Value::object(crypto));
    }

    // customElements.
    Object* registry_proto = rt.newObject();
    illegal(u"CustomElementRegistry", registry_proto, nullptr);
    Object* registry = rt.newObject(registry_proto);
    rt.put(g, u"customElements", Value::object(registry));
    method(registry, u"define", 2, [self](Runtime& rt, const Value&, Args a) {
        const std::string name = js::utf8(rt.toStringValue(arg(a, 0)));
        const Value ctor = arg(a, 1);
        if (!rt.isConstructor(ctor)) rt.throwError("TypeError", "customElements.define needs a class");
        if (!validCustomName(name)) domError(rt, "SyntaxError", "'" + name + "' isn't a valid custom element name");
        if (self->custom_definitions.count(name)) domError(rt, "NotSupportedError", "'" + name + "' is already defined");
        if (const auto by = self->definition_by_ctor.find(ctor.asObject()); by != self->definition_by_ctor.end())
            domError(rt, "NotSupportedError", "this class is already defined as '" + by->second->name + "'");
        CustomDefinition def;
        def.name = name;
        def.local_name = name;
        if (arg(a, 2).isObject()) {
            const Value ext = rt.get(arg(a, 2), u"extends");
            if (!ext.isUndefined()) {
                const std::string e = js::utf8(rt.toStringValue(ext));
                if (validCustomName(e)) domError(rt, "NotSupportedError", "a custom element can't extend another custom element");
                def.local_name = e;
            }
        }
        def.ctor = ctor.asObject();
        const Value proto = rt.get(ctor, u"prototype");
        if (!proto.isObject()) rt.throwError("TypeError", "the class's prototype isn't an object");
        def.proto = proto.asObject();
        def.connected = rt.get(proto, u"connectedCallback");
        def.disconnected = rt.get(proto, u"disconnectedCallback");
        def.adopted = rt.get(proto, u"adoptedCallback");
        def.attribute_changed = rt.get(proto, u"attributeChangedCallback");
        if (rt.isCallable(def.attribute_changed)) {
            const Value observed = rt.get(ctor, u"observedAttributes");
            if (!observed.isUndefined())
                for (const Value& v : rt.iterateToList(observed)) def.observed.push_back(js::utf8(rt.toStringValue(v)));
        }
        self->custom_definitions[name] = def;
        const CustomDefinition& kept = self->custom_definitions[name];
        self->definition_by_ctor[kept.ctor] = &kept;
        // Upgrade what's already in the document, in tree order.
        std::vector<Node*> els;
        shadowIncluding(self->doc.root(), els);
        for (Node* el : els)
            if (self->definitionFor(el) == &kept) self->upgrade(el, kept);
        if (const auto it = self->when_defined.find(name); it != self->when_defined.end()) {
            Object* p = it->second;
            self->when_defined.erase(it);
            rt.resolvePromise(p, ctor);
        }
        return Value::undefined();
    });
    method(registry, u"get", 1, [self](Runtime& rt, const Value&, Args a) {
        const auto it = self->custom_definitions.find(js::utf8(rt.toStringValue(arg(a, 0))));
        return it == self->custom_definitions.end() ? Value::undefined() : Value::object(it->second.ctor);
    });
    method(registry, u"getName", 1, [self](Runtime&, const Value&, Args a) {
        if (!arg(a, 0).isObject()) return Value::null();
        const auto by = self->definition_by_ctor.find(arg(a, 0).asObject());
        return by == self->definition_by_ctor.end() ? Value::null() : str(by->second->name);
    });
    method(registry, u"whenDefined", 1, [self](Runtime& rt, const Value&, Args a) {
        const std::string name = js::utf8(rt.toStringValue(arg(a, 0)));
        Object* p = rt.newPromise();
        if (!validCustomName(name)) {
            Object* e = rt.newError("Error", "'" + name + "' isn't a valid custom element name");
            rt.put(e, u"name", str("SyntaxError"), js::kWritable | js::kConfigurable);
            rt.rejectPromise(p, Value::object(e));
            return Value::object(p);
        }
        if (const auto it = self->custom_definitions.find(name); it != self->custom_definitions.end()) {
            rt.resolvePromise(p, Value::object(it->second.ctor));
            return Value::object(p);
        }
        Object*& pending = self->when_defined[name];
        if (!pending) pending = p;
        return Value::object(pending);
    });
    method(registry, u"upgrade", 1, [self](Runtime&, const Value&, Args a) {
        if (Node* root = self->node(arg(a, 0))) {
            std::vector<Node*> els;
            shadowIncluding(root, els);
            for (Node* el : els)
                if (const CustomDefinition* d = self->definitionFor(el)) self->upgrade(el, *d);
        }
        return Value::undefined();
    });

    // MutationObserver.
    proto_mutation_observer = rt.newObject();
    {
        Object* c = rt.newFunction(u"MutationObserver", 1, [self](Runtime& rt, const Value&, Args a) {
            Object* nt = rt.construct_target;
            if (!nt) rt.throwError("TypeError", "MutationObserver must be made with new");
            if (!rt.isCallable(arg(a, 0))) rt.throwError("TypeError", "MutationObserver needs a callback");
            const Value pv = rt.get(Value::object(nt), u"prototype");
            Object* o = rt.newObject(pv.isObject() ? pv.asObject() : self->proto_mutation_observer);
            // (The prototype marks it as one, whatever it's a subclass's; then which it was.)
            o->slots = {arg(a, 0), Value::object(self->proto_mutation_observer), Value::number(++self->observers_made)};
            return Value::object(o);
        }, true);
        rt.put(c, u"prototype", Value::object(proto_mutation_observer), 0);
        rt.put(proto_mutation_observer, PropertyKey(rt.sym_to_string_tag), Value::string(u"MutationObserver"), js::kConfigurable);
        rt.put(proto_mutation_observer, u"constructor", Value::object(c));
        rt.put(g, u"MutationObserver", Value::object(c));
        rt.put(g, u"WebKitMutationObserver", Value::object(c));
    }
    // Null: it observes nothing now (and isn't to: `make`).
    const auto stateOf = [self](Runtime& rt, const Value& t, bool make = false) -> ObserverState* {
        Object* const o = t.isObject() ? t.asObject() : nullptr;
        if (!o || o->slots.size() != 3 || !o->slots[1].isObject() || o->slots[1].asObject() != self->proto_mutation_observer)
            rt.throwError("TypeError", "not a MutationObserver");
        const double made = o->slots[2].asNumber();
        const auto at = std::ranges::lower_bound(self->observers, made, {}, [](const auto& s) { return s->made; });
        if (at != self->observers.end() && (*at)->object == o) return at->get();
        if (!make) return nullptr;
        auto state = std::make_shared<ObserverState>();
        state->object = o;
        state->made = made;
        return self->observers.insert(at, std::move(state))->get();
    };
    method(proto_mutation_observer, u"observe", 2, [self, stateOf](Runtime& rt, const Value& t, Args a) {
        (void)stateOf(rt, t);
        Node* target = self->node(arg(a, 0));
        if (!target) rt.throwError("TypeError", "observe needs a node");
        Registration r;
        const Value opts = arg(a, 1);
        const auto flag = [&](const char16_t* k, bool& into) {
            if (!opts.isObject()) return false;
            const Value v = rt.get(opts, k);
            if (v.isUndefined()) return false;
            into = rt.toBoolean(v);
            return true;
        };
        flag(u"childList", r.child_list);
        flag(u"subtree", r.subtree);
        const bool has_attributes = flag(u"attributes", r.attributes);
        const bool has_cdata = flag(u"characterData", r.character_data);
        if (flag(u"attributeOldValue", r.attribute_old_value) && !has_attributes) r.attributes = true;
        if (flag(u"characterDataOldValue", r.character_data_old_value) && !has_cdata) r.character_data = true;
        if (opts.isObject()) {
            const Value filter = rt.get(opts, u"attributeFilter");
            if (!filter.isUndefined()) {
                for (const Value& v : rt.iterateToList(filter)) r.attribute_filter.push_back(js::utf8(rt.toStringValue(v)));
                r.has_filter = true;
                if (!has_attributes) r.attributes = true;
            }
        }
        if (!r.child_list && !r.attributes && !r.character_data)
            rt.throwError("TypeError", "observe needs childList, attributes or characterData");
        ObserverState* const st = stateOf(rt, t, true);   // (after the options, whose getters may do anything)
        r.observer = st;
        auto& list = self->registrations[target];
        for (Registration& existing : list)
            if (existing.observer == st) {
                existing = r;
                return Value::undefined();
            }
        list.push_back(r);
        return Value::undefined();
    });
    method(proto_mutation_observer, u"disconnect", 0, [self, stateOf](Runtime& rt, const Value& t, Args) {
        ObserverState* const st = stateOf(rt, t);
        if (!st) return Value::undefined();
        for (auto it = self->registrations.begin(); it != self->registrations.end();) {
            auto& v = it->second;
            v.erase(std::remove_if(v.begin(), v.end(), [&](const Registration& r) { return r.observer == st; }), v.end());
            it = v.empty() ? self->registrations.erase(it) : std::next(it);
        }
        st->records.clear();   // (what's telling them now may hold it still)
        std::erase_if(self->observers, [&](const auto& o) { return o.get() == st; });
        return Value::undefined();
    });
    method(proto_mutation_observer, u"takeRecords", 0, [stateOf](Runtime& rt, const Value& t, Args) {
        ObserverState* const st = stateOf(rt, t);
        if (!st) return Value::object(rt.newArray({}));
        std::vector<Value> recs;
        for (Object* r : st->records) recs.push_back(Value::object(r));
        st->records.clear();
        return Value::object(rt.newArray(std::move(recs)));
    });

    // Constructible stylesheets, and adoptedStyleSheets on shadow roots and the document.
    Object* sheet_proto = rt.newObject();
    {
        Object* c = rt.newFunction(u"CSSStyleSheet", 0, [sheet_proto](Runtime& rt, const Value&, Args) {
            Object* nt = rt.construct_target;
            if (!nt) rt.throwError("TypeError", "CSSStyleSheet must be made with new");
            const Value pv = rt.get(Value::object(nt), u"prototype");
            Object* s = rt.newObject(pv.isObject() ? pv.asObject() : sheet_proto);
            s->primitive = Value::string(u"");
            return Value::object(s);
        }, true);
        rt.put(c, u"prototype", Value::object(sheet_proto), 0);
        rt.put(sheet_proto, u"constructor", Value::object(c));
        rt.put(g, u"CSSStyleSheet", Value::object(c));
    }
    const auto resync = [self] {
        // Every adopter's sheets as text again: a sheet's change shows wherever it's adopted.
        for (auto& [node, arr] : self->adopters) self->syncAdopted(node, arr);
        self->dirty = true;
    };
    // __xwebFontRules(css): the @font-face rules of what's in document.fonts, in the place of the last.
    method(g, u"__xwebFontRules", 1, [self](Runtime& rt, const Value&, Args a) {
        const std::string css = js::utf8(rt.toStringValue(arg(a, 0)));
        std::vector<SheetText>& sheets = self->doc.root()->makeRare().adopted_css;
        std::erase(sheets, self->font_rules);
        self->font_rules = css.empty() ? nullptr : std::make_shared<const std::string>(css);
        if (self->font_rules) sheets.push_back(self->font_rules);
        self->dirty = true;
        return Value::undefined();
    });
    method(sheet_proto, u"replaceSync", 1, [self, resync](Runtime& rt, const Value& t, Args a) {
        if (!t.isObject()) rt.throwError("TypeError", "not a CSSStyleSheet");
        t.asObject()->primitive = Value::string(rt.toString(arg(a, 0)));
        self->sheet_texts.erase(t.asObject());
        resync();
        return Value::undefined();
    });
    method(sheet_proto, u"replace", 1, [self, resync](Runtime& rt, const Value& t, Args a) {
        if (!t.isObject()) rt.throwError("TypeError", "not a CSSStyleSheet");
        t.asObject()->primitive = Value::string(rt.toString(arg(a, 0)));
        self->sheet_texts.erase(t.asObject());
        resync();
        Object* p = rt.newPromise();
        rt.resolvePromise(p, t);
        return Value::object(p);
    });
    // An element's sheet keeps the rules added to it on the element, where styling reads them.
    const auto owner = [](const Value& t) -> Node* {
        return t.isObject() && t.asObject()->host_kind == kOwnedSheet ? static_cast<Node*>(t.asObject()->host) : nullptr;
    };
    accessor(sheet_proto, u"href", [self, owner](Runtime&, const Value& t, Args) {
        Node* n = owner(t);
        const std::string* href = n && n->isHtml("link") ? n->attr("href") : nullptr;
        return href ? Value::string(js::utf16(resolveUrl(self->host.base, *href))) : Value::null();
    });
    // What the prelude gives every rule: style, cssRules.
    Object* const rule_proto = rt.newObject();
    rt.put(sheet_proto, u"[[rule]]", Value::object(rule_proto), 0);
    const auto rulesOf = [self, owner, rule_proto](Runtime& rt, const Value& t) -> Value {
        std::vector<Value> rules;
        const auto add = [&](std::u16string_view text) {
            // (Past the comments before it too: they aren't the rule's, and its cssText and
            // selectorText had them: weather.go.kr's "/* 말풍선 본체 */ .sfc-main>div".)
            for (;;) {
                while (!text.empty() && (text.front() == u' ' || text.front() == u'\n' || text.front() == u'\t' || text.front() == u'\r')) text.remove_prefix(1);
                if (text.size() < 2 || text[0] != u'/' || text[1] != u'*') break;
                const size_t end = text.find(u"*/", 2);
                text.remove_prefix(end == std::u16string_view::npos ? text.size() : end + 2);
            }
            if (text.empty() || rules.size() >= 100000) return;
            Object* r = rt.newObject();
            r->prototype = rule_proto;
            rt.put(r, u"cssText", Value::string(std::u16string(text)), js::kEnumerable | js::kConfigurable);
            rt.put(r, u"[[sheet]]", t, 0);
            // What kind it is, and a style rule's selector (react-native-web reads its own
            // empty "[stylesheet-group=...]{}" rules' selectorText back: zigbang.com's app
            // stopped on undefined.split).
            int type = 1;
            if (text.front() == u'@') {
                const std::u16string_view at = text.substr(1, text.find_first_of(u" \t\n{(;") - 1);
                type = at == u"media" ? 4 : at == u"font-face" ? 5 : at == u"keyframes" || at == u"-webkit-keyframes" ? 7 : at == u"import" ? 3 :
                       at == u"supports" ? 12 : at == u"namespace" ? 10 : at == u"page" ? 6 : 0;
            } else if (const size_t brace = text.find(u'{'); brace != std::u16string_view::npos) {
                // As a browser gives it back: no comments, each run of spaces one, ", " between
                // selectors (strings left as they are).
                const std::u16string_view raw = text.substr(0, brace);
                std::u16string sel;
                char16_t quote = 0;
                bool space = false;
                for (size_t i = 0; i < raw.size(); ++i) {
                    const char16_t c = raw[i];
                    if (quote) {
                        sel += c;
                        if (c == u'\\' && i + 1 < raw.size()) sel += raw[++i];
                        else if (c == quote) quote = 0;
                        continue;
                    }
                    if (c == u'/' && i + 1 < raw.size() && raw[i + 1] == u'*') {
                        const size_t end = raw.find(u"*/", i + 2);
                        i = end == std::u16string_view::npos ? raw.size() : end + 1;
                        space = true;
                        continue;
                    }
                    if (c == u' ' || c == u'\n' || c == u'\t' || c == u'\r' || c == u'\f') {
                        space = true;
                        continue;
                    }
                    if (c == u',') {
                        while (!sel.empty() && sel.back() == u' ') sel.pop_back();
                        sel += u", ";
                        space = false;
                        continue;
                    }
                    if (space && !sel.empty() && sel.back() != u' ') sel += u' ';
                    space = false;
                    if (c == u'"' || c == u'\'') quote = c;
                    sel += c;
                }
                while (!sel.empty() && sel.back() == u' ') sel.pop_back();
                rt.put(r, u"[[selector]]", Value::string(std::move(sel)), js::kWritable);
            }
            rt.put(r, u"type", Value::number(type), js::kEnumerable);
            rules.push_back(Value::object(r));
        };
        // A sheet's text, rule by rule: split where a top-level block or statement ends
        // (strings and comments don't count).
        const auto split = [&](const std::u16string& css) {
            size_t start = 0;
            int depth = 0;
            char16_t quote = 0;
            for (size_t i = 0; i < css.size(); ++i) {
                const char16_t c = css[i];
                if (quote) {
                    if (c == u'\\') ++i;
                    else if (c == quote) quote = 0;
                    continue;
                }
                if (c == u'/' && i + 1 < css.size() && css[i + 1] == u'*') {
                    const size_t end = css.find(u"*/", i + 2);
                    if (end == std::u16string::npos) break;
                    if (depth == 0 && start == i) start = end + 2;
                    i = end + 1;
                    continue;
                }
                if (c == u'"' || c == u'\'') quote = c;
                else if (c == u'{') ++depth;
                else if (c == u'}' && depth > 0 && --depth == 0) { add(std::u16string_view(css).substr(start, i + 1 - start)); start = i + 1; }
                else if (c == u';' && depth == 0) { add(std::u16string_view(css).substr(start, i + 1 - start)); start = i + 1; }
            }
        };
        if (!t.isObject()) return Value::object(rt.newArray({}));
        Object* const sheet = t.asObject();
        const PropertyKey kept_key(u"[[rules]]");
        Object* kept = nullptr;
        if (const js::Property* p = sheet->own(kept_key); p && p->value.isObject()) kept = p->value.asObject();
        Impl::SheetRules& made_of = self->sheet_rules[sheet];
        if (!kept) made_of = {};   // (or another sheet's, gone, that was there before)
        const auto keep = [&] {
            if (kept) {
                kept->elements = std::move(rules);
                return Value::object(kept);
            }
            Object* list = rt.newArray(std::move(rules));
            rt.put(sheet, kept_key, Value::object(list), 0);
            return Value::object(list);
        };
        // Made again only from a text that isn't the one it was made of.
        const auto fromText = [&](const auto& text, const auto& wide) {
            const size_t size = text.size(), hash = std::hash<std::decay_t<decltype(text)>>{}(text);
            if (kept && made_of.from_text && made_of.text_size == size && made_of.text_hash == hash) return Value::object(kept);
            made_of = {size, hash, true, {}};
            split(wide(text));
            return keep();
        };
        const auto wide = [](const std::string& s) { return js::utf16(s); };
        if (Node* n = owner(t)) {
            // Rules a script put in; else the <style>'s own text, or the <link>'s sheet's
            // (no rules at all was each page's sheets to a script reading them).
            if (n->own_rules || !n->rare().adopted_css.empty()) {
                // Those that were there before, as they were: from where they differ, made.
                size_t same = 0;
                if (kept && !made_of.from_text && kept->elements.size() == made_of.adopted.size())
                    while (same < made_of.adopted.size() && same < n->rare().adopted_css.size() && made_of.adopted[same] == n->rare().adopted_css[same]) ++same;
                const bool more_only = kept && same > 0 && same == made_of.adopted.size();
                if (!more_only && same > 0) rules.assign(kept->elements.begin(), kept->elements.begin() + static_cast<ptrdiff_t>(same));
                // (And those after a rule put in or taken out.)
                size_t after = 0;
                if (kept && !more_only && !made_of.from_text && kept->elements.size() == made_of.adopted.size())
                    while (after < made_of.adopted.size() - same && after < n->rare().adopted_css.size() - same &&
                           made_of.adopted[made_of.adopted.size() - 1 - after] == n->rare().adopted_css[n->rare().adopted_css.size() - 1 - after]) ++after;
                for (size_t i = same; i < n->rare().adopted_css.size() - after; ++i) add(js::utf16(*n->rare().adopted_css[i]));
                if (after) rules.insert(rules.end(), kept->elements.end() - static_cast<ptrdiff_t>(after), kept->elements.end());
                made_of.from_text = false;
                made_of.adopted.resize(same);
                made_of.adopted.insert(made_of.adopted.end(), n->rare().adopted_css.begin() + static_cast<ptrdiff_t>(same), n->rare().adopted_css.end());
                if (!more_only) return keep();
                kept->elements.insert(kept->elements.end(), rules.begin(), rules.end());
                return Value::object(kept);
            } else if (n->isHtml("style")) {
                return fromText(n->textContent(), wide);
            } else if (const std::string* href = n->isHtml("link") ? n->attr("href") : nullptr; href && self->host.sheet_text) {
                if (const auto text = self->host.sheet_text(resolveUrl(self->host.base, *href))) return fromText(*text, wide);
            }
        } else if (sheet->primitive.isString()) {
            const std::u16string text(sheet->primitive.asString());
            return fromText(text, [](const std::u16string& s) { return s; });
        }
        made_of = {};
        return keep();
    };
    accessor(sheet_proto, u"cssRules", [rulesOf](Runtime& rt, const Value& t, Args) { return rulesOf(rt, t); });
    // A change to its rules: `change` is given their texts. An element's are all on the element
    // from then on (own_rules); another sheet's are its text again. The rules that stay the same
    // are the same objects after.
    const auto changeRules = [self, owner, rulesOf, resync](Runtime& rt, const Value& t, const std::function<void(std::vector<SheetText>&)>& change) {
        if (!t.isObject()) rt.throwError("TypeError", "not a CSSStyleSheet");
        const Value list = rulesOf(rt, t);
        Impl::SheetRules& made_of = self->sheet_rules[t.asObject()];
        const auto textOf = [&rt](const Value& r) { return std::make_shared<const std::string>(js::utf8(rt.toStringValue(rt.get(r, u"cssText")))); };
        if (Node* n = owner(t)) {
            const std::string* href = n->isHtml("link") ? n->attr("href") : nullptr;
            // (A <link>'s file not here yet: what's put in goes with it when it is.)
            const bool here = !href || (self->host.sheet_text && self->host.sheet_text(resolveUrl(self->host.base, *href)));
            if (!n->own_rules && here && n->rare().adopted_css.empty()) {
                for (const Value& r : list.asObject()->elements) n->makeRare().adopted_css.push_back(textOf(r));
                made_of.from_text = false;
                made_of.adopted = n->rare().adopted_css;
                n->own_rules = true;
            }
            change(n->makeRare().adopted_css);
            self->dirty = true;
            (void)rulesOf(rt, t);   // (a list a script holds has the change)
            return;
        }
        std::vector<SheetText> texts;
        for (const Value& r : list.asObject()->elements) texts.push_back(textOf(r));
        change(texts);
        std::string all;
        for (const SheetText& x : texts) all += (all.empty() ? "" : "\n") + *x;
        t.asObject()->primitive = Value::string(js::utf16(all));
        self->sheet_texts.erase(t.asObject());
        (void)rulesOf(rt, t);
        resync();
    };
    method(sheet_proto, u"insertRule", 1, [changeRules](Runtime& rt, const Value& t, Args a) {
        const std::string rule = js::utf8(rt.toStringValue(arg(a, 0)));
        const double at = arg(a, 1).isUndefined() ? 0 : rt.toIntegerOrInfinity(arg(a, 1));
        changeRules(rt, t, [&](std::vector<SheetText>& rules) {
            if (at < 0 || at > static_cast<double>(rules.size())) domError(rt, "IndexSizeError", "there's no such rule index");
            if (rules.size() >= 100000) domError(rt, "QuotaExceededError", "too many rules");
            rules.insert(rules.begin() + static_cast<ptrdiff_t>(at), std::make_shared<const std::string>(rule));
        });
        return Value::number(at);
    });
    for (const char16_t* name : {u"deleteRule", u"removeRule"})
        method(sheet_proto, name, 1, [changeRules](Runtime& rt, const Value& t, Args a) {
            const double at = rt.toIntegerOrInfinity(arg(a, 0));
            changeRules(rt, t, [&](std::vector<SheetText>& rules) {
                if (at < 0 || at >= static_cast<double>(rules.size())) domError(rt, "IndexSizeError", "there's no such rule index");
                rules.erase(rules.begin() + static_cast<ptrdiff_t>(at));
            });
            return Value::undefined();
        });
    // For the prelude: rule (arg 0) of this sheet has another text now (its style or selector written to).
    method(sheet_proto, u"[[setRule]]", 2, [self, owner, rulesOf, changeRules](Runtime& rt, const Value& t, Args a) {
        if (!t.isObject() || !arg(a, 0).isObject()) return Value::undefined();
        const std::u16string text(rt.toStringValue(arg(a, 1)));
        const Value list = rulesOf(rt, t);
        const std::vector<Value>& rules = list.asObject()->elements;
        size_t at = 0;
        while (at < rules.size() && !(rules[at].isObject() && rules[at].asObject() == arg(a, 0).asObject())) ++at;
        if (at == rules.size()) return Value::undefined();   // (taken out of the sheet: nothing shows it)
        std::vector<Value> as_was = rules;
        rt.temp_lists.push_back(&as_was);
        struct Unroot { Runtime& rt; ~Unroot() { rt.temp_lists.pop_back(); } } unroot{rt};
        changeRules(rt, t, [&](std::vector<SheetText>& texts) {
            if (at < texts.size()) texts[at] = std::make_shared<const std::string>(js::utf8(text));
        });
        // The list as it was, that rule with it: made of this now.
        list.asObject()->elements = as_was;
        Impl::SheetRules& made_of = self->sheet_rules[t.asObject()];
        if (Node* n = owner(t)) {
            made_of.adopted = n->rare().adopted_css;
        } else {
            const std::u16string whole(t.asObject()->primitive.asString());
            made_of = {whole.size(), std::hash<std::u16string>{}(whole), true, {}};
        }
        return Value::undefined();
    });
    accessor(sheet_proto, u"ownerNode", [self, owner](Runtime&, const Value& t, Args) { return self->wrap(owner(t)); });
    // <style>.sheet and <link rel=stylesheet>.sheet, one each, kept on the element's wrapper.
    const auto sheetOf = [self, sheet_proto](Runtime& rt, Node* n) -> Value {
        if (!n) return Value::null();
        if (n->isHtml("link")) {
            const std::string* rel = n->attr("rel");
            if (!rel || lower(*rel).find("stylesheet") == std::string::npos) return Value::null();
        } else if (!n->isHtml("style")) {
            return Value::null();
        }
        const Value w = self->wrap(n);
        const PropertyKey key(u"\u0000sheet");
        if (const js::Property* p = w.asObject()->own(key)) return p->value;
        Object* s = rt.newObject(sheet_proto);
        s->host = n;
        s->host_kind = kOwnedSheet;
        rt.put(w.asObject(), key, Value::object(s), 0);
        return Value::object(s);
    };
    for (const char* iface : {"HTMLStyleElement", "HTMLLinkElement"})
        if (Object* proto = interface_protos[iface])
            accessor(proto, u"sheet", [self, sheetOf](Runtime& rt, const Value& t, Args) { return sheetOf(rt, self->thisElement(t)); });
    accessor(proto_document, u"styleSheets", [self, sheetOf](Runtime& rt, const Value&, Args) {
        std::vector<Value> sheets;
        std::vector<Node*> todo{self->doc.root()};
        while (!todo.empty() && sheets.size() < 10000) {
            Node* n = todo.back();
            todo.pop_back();
            if (n->isHtml("style") || n->isHtml("link")) {
                const Value s = sheetOf(rt, n);
                if (s.isObject()) sheets.push_back(s);
            }
            todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        }
        Object* list = rt.newArray(std::move(sheets));
        rt.method(list, u"item", 1, [](Runtime& r, const Value& t, Args a) {
            const Value v = r.get(t, PropertyKey(js::utf16(std::to_string(static_cast<long long>(r.toIntegerOrInfinity(arg(a, 0)))))));
            return v.isUndefined() ? Value::null() : v;
        });
        return Value::object(list);
    });
    const auto adoptedAccessor = [self](Object* o, bool document) {
        self->accessor(o, u"adoptedStyleSheets", [self, document](Runtime& rt, const Value& t, Args) {
            Node* n = document ? self->doc.root() : self->thisNode(t);
            for (auto& [node, arr] : self->adopters)
                if (node == n) return Value::object(arr);
            Object* arr = rt.newArray();
            self->adopters.emplace_back(n, arr);
            return Value::object(arr);
        }, [self, document](Runtime& rt, const Value& t, Args a) {
            Node* n = document ? self->doc.root() : self->thisNode(t);
            Object* arr = rt.newArray(rt.iterateToList(arg(a, 0)));
            bool found = false;
            for (auto& [node, existing] : self->adopters)
                if (node == n) {
                    existing = arr;
                    found = true;
                }
            if (!found) self->adopters.emplace_back(n, arr);
            self->syncAdopted(n, arr);
            self->dirty = true;
            return Value::undefined();
        });
    };
    adoptedAccessor(proto_shadow_root, false);
    adoptedAccessor(proto_document, true);
}

}  // namespace fbx::xweb

