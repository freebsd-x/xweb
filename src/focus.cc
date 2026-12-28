#include "xweb/focus.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace fbx::xweb {
namespace {

// A tabindex as HTML reads it: spaces, a sign, digits; what follows them doesn't matter.
std::optional<long> tabIndex(const Node* n) {
    const std::string* v = n->attr("tabindex");
    if (!v) return std::nullopt;
    char* end = nullptr;
    const long i = std::strtol(v->c_str(), &end, 10);
    if (end == v->c_str()) return std::nullopt;
    return i;
}

// Every node under `root` as it's rendered, in order. `visit` says whether to go into it.
template <typename F>
void walk(const Node* root, F&& visit) {
    std::vector<const Node*> todo{root}, children;
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (!visit(n)) continue;
        children.clear();
        composedChildren(n, children);
        todo.insert(todo.end(), children.rbegin(), children.rend());
    }
}

using Group = std::pair<const Node*, std::string>;   // its form, its name
std::optional<Group> groupOf(const Node* n) {
    if (controlKind(n) != ControlKind::Radio) return std::nullopt;
    const std::string* name = n->attr("name");
    if (!name || name->empty()) return std::nullopt;
    return Group{formOwner(n), *name};
}

bool isSummary(const Node* n) {
    if (!n->isHtml("summary") || !n->parent || !n->parent->isHtml("details")) return false;
    for (const Node* c : n->parent->children)
        if (c->isHtml("summary")) return c == n;   // (only its first is one)
    return false;
}

}  // namespace

bool isEditable(const Node* n) {
    for (; n; n = n->parent) {
        const std::string* v = n->isElement() ? n->attr("contenteditable") : nullptr;
        if (!v) continue;
        const auto is = [&](std::string_view what) {
            return std::ranges::equal(*v, what, [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; });
        };
        if (v->empty() || is("true") || is("plaintext-only")) return true;
        if (is("false")) return false;   // (any other word: as what it's in)
    }
    return false;
}

const Node* editingHost(const Node* n) {
    if (!isEditable(n)) return nullptr;
    const Node* host = n;
    while (host->parent && isEditable(host->parent)) host = host->parent;
    return host;
}

bool isTabStop(const Node* n) {
    if (!isFocusable(n)) return false;
    const auto index = tabIndex(n);
    return !index || *index >= 0;
}

bool isFocusable(const Node* n) {
    if (!n || !n->isElement()) return false;
    const auto index = tabIndex(n);
    const ControlKind k = controlKind(n);
    if (k == ControlKind::Hidden) return false;
    if (k != ControlKind::None) return !isDisabled(n);
    if (index || editingHost(n) == n) return true;
    return ((n->isHtml("a") || n->isHtml("area")) && n->attr("href")) || n->isHtml("iframe") || isSummary(n);
}

std::vector<const Node*> tabStops(const Node* root, const FormState& forms, const std::function<bool(const Node*)>& shown,
                                  const std::function<bool(const Node*)>& scrolls) {
    std::vector<const Node*> stops, boxes;   // (boxes: stops only as they scroll)
    std::map<Group, const Node*> stands;   // for its group: the one that's on, or else its first
    walk(root, [&](const Node* n) {
        if (n->isElement() && n->attr("inert")) return false;
        if (!isTabStop(n)) {
            if (n->isElement() && scrolls && scrolls(n) && tabIndex(n).value_or(0) >= 0 && shown(n)) {
                boxes.push_back(n);
                stops.push_back(n);
            }
            return true;
        }
        if (!shown(n)) return true;
        stops.push_back(n);
        if (const auto g = groupOf(n)) {
            const auto [it, first] = stands.emplace(*g, n);
            if (!first && forms.checked(n) && !forms.checked(it->second)) it->second = n;
        }
        return true;
    });
    std::erase_if(stops, [&](const Node* n) {
        const auto g = groupOf(n);
        return g && stands.at(*g) != n;
    });
    if (!boxes.empty()) {
        const std::vector<const Node*> all = stops;
        std::erase_if(stops, [&](const Node* n) {
            return std::find(boxes.begin(), boxes.end(), n) != boxes.end() &&
                   std::any_of(all.begin(), all.end(), [&](const Node* in) { return in != n && isOrHolds(n, in); });
        });
    }
    const auto rank = [](const Node* n) {
        const long i = tabIndex(n).value_or(0);
        return std::pair{i <= 0, i};
    };
    std::stable_sort(stops.begin(), stops.end(), [&](const Node* a, const Node* b) { return rank(a) < rank(b); });
    return stops;
}

const Node* nextTabStop(const std::vector<const Node*>& stops, const Node* root, const Node* from, bool forward) {
    if (stops.empty()) return nullptr;
    if (const auto it = std::find(stops.begin(), stops.end(), from); it != stops.end()) {
        if (forward) return it + 1 == stops.end() ? nullptr : *(it + 1);
        return it == stops.begin() ? nullptr : *(it - 1);
    }
    // Not one of them: the nearest after it on the page, or before it.
    const Node* before = nullptr;
    const Node* after = nullptr;
    bool passed = false;
    if (from)
        walk(root, [&](const Node* n) {
            if (n == from) passed = true;
            else if (std::find(stops.begin(), stops.end(), n) != stops.end()) {
                if (!passed) before = n;
                else if (!after) after = n;
            }
            return !after;
        });
    if (!passed) return forward ? stops.front() : stops.back();
    return forward ? after : before;
}

const Node* nextRadio(const Node* root, const Node* radio, bool forward, const std::function<bool(const Node*)>& shown) {
    const auto group = groupOf(radio);
    if (!group) return nullptr;
    std::vector<const Node*> all;
    walk(root, [&](const Node* n) {
        if (n == radio || (groupOf(n) == group && !isDisabled(n) && shown(n))) all.push_back(n);
        return true;
    });
    const auto it = std::find(all.begin(), all.end(), radio);
    if (it == all.end() || all.size() < 2) return nullptr;
    const size_t at = static_cast<size_t>(it - all.begin());
    return all[forward ? (at + 1) % all.size() : (at + all.size() - 1) % all.size()];
}

}  // namespace fbx::xweb
