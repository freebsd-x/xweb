#pragma once

// Tab on a page: what it comes to, and in what order (HTML's sequential focus navigation).

#include <functional>
#include <vector>

#include "xweb/dom.h"
#include "xweb/forms.h"

namespace fbx::xweb {

// Whether `n` can be come to by Tab, were it shown: a link, a control that isn't disabled, a
// <details>' summary, a frame, an editing host, or what has a tabindex; and none with a tabindex below 0.
[[nodiscard]] bool isTabStop(const Node* n);

// Whether what's in `n` can be written in: the nearest contenteditable around it that says.
[[nodiscard]] bool isEditable(const Node* n);
// The box of what's written in that `n` is in, or is: the outermost that's editable (null: none).
// It's what has the keyboard, and a selection begun in it stays in it.
[[nodiscard]] const Node* editingHost(const Node* n);

// Whether a script's focus() can give it the keyboard: what Tab comes to, and what has a
// tabindex below 0 (the items of a menu, which the arrows go through).
[[nodiscard]] bool isFocusable(const Node* n);

// The stops under `root`, in Tab's order: those with a tabindex above 0 first, by it, then the
// rest as the page has them (its shadow trees too). Not what's inert or not `shown`; and of a
// group of radio buttons only the one that's on, or else the first. What `scrolls` by itself
// is one too, for the keys to scroll it, unless a stop in it takes them there.
[[nodiscard]] std::vector<const Node*> tabStops(const Node* root, const FormState& forms, const std::function<bool(const Node*)>& shown,
                                                const std::function<bool(const Node*)>& scrolls = {});

// The one after `from` (before, not `forward`), or null past the last. `from` needn't be a stop
// itself (what was pressed with the mouse); null, or gone from the page: from the start.
[[nodiscard]] const Node* nextTabStop(const std::vector<const Node*>& stops, const Node* root, const Node* from, bool forward);

// The radio button the arrows go to from `radio`: the next of its group that's `shown` and not
// disabled, round the ends. Null when there's no other.
[[nodiscard]] const Node* nextRadio(const Node* root, const Node* radio, bool forward, const std::function<bool(const Node*)>& shown);

}  // namespace fbx::xweb
