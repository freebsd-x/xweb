#pragma once

// Forms: what each control holds while the page is open, and what submitting a form
// sends, as the HTML spec has it (constructing the entry list, then encoding it).

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "xweb/dom.h"

namespace fbx::xweb {

enum class ControlKind {
    None,
    Text,       // text, search, email, url, tel, number and the rest typed into
    Password,
    Checkbox,
    Radio,
    Submit,     // <input type=submit>, <button> (type submit, the default)
    Image,      // <input type=image>: a submit button
    Reset,      // <input type=reset>, <button type=reset>
    Button,     // <input type=button>, <button type=button>: does nothing without scripts
    Range,      // <input type=range>: a slider
    Color,      // <input type=color>
    Hidden,
    File,       // <input type=file>: the browser asks which, and gives them with setFiles()
    TextArea,
    Select,
};

[[nodiscard]] ControlKind controlKind(const Node* n);
[[nodiscard]] inline bool isTypedInto(ControlKind k) { return k == ControlKind::Text || k == ControlKind::Password || k == ControlKind::TextArea; }
class FormState;
// :placeholder-shown: a field typed into, with a placeholder, and nothing in it now.
[[nodiscard]] bool placeholderShown(const Node* control, const FormState* forms);
// :required, :optional, :valid, :invalid, :in-range, :out-of-range, :read-only, :read-write,
// :disabled and :enabled, as the control is now; none for any other name. (A pattern="" isn't
// asked here: that's valid.)
// Whether anything has asked for :user-valid or :user-invalid yet: till then a field's being
// answered changes nothing that's drawn.
[[nodiscard]] bool answersMatter();
[[nodiscard]] std::optional<bool> controlState(std::string_view pseudo, const Node* el, const FormState* forms);
// Disabled itself, or inside a disabled <fieldset> (but not in its first <legend>).
[[nodiscard]] bool isDisabled(const Node* control);
// Whether that's a number as a number's field has it: digits, a sign, a point, an exponent.
[[nodiscard]] bool isFormNumber(std::string_view text);
// The form it belongs to: its form="" attribute's, or the nearest <form> around it.
[[nodiscard]] const Node* formOwner(const Node* control);
// A form's fields and buttons, as the page has them in order.
[[nodiscard]] std::vector<const Node*> controlsOf(const Node* form);
[[nodiscard]] bool isSubmitButton(ControlKind k);
// A <select>'s options, optgroups looked into, in order.
[[nodiscard]] std::vector<const Node*> optionsOf(const Node* select);
// What a <label> labels: its for="" target, or the first control inside it.
[[nodiscard]] const Node* labelledControl(const Node* label);

// What was done to a field's text, with the caret at `caret` before: event.inputType and, for
// something put in, that.
struct Typed {
    const char* type;
    std::string data;
};
// What a field of its type can have of `v`: a slider's is a number in its range, a colour's
// is one, a day there isn't is nothing.
[[nodiscard]] std::string fieldValue(const Node* control, std::string v);
// A slider: how far along `value` is (0 to 1), what's at a place along it, and what is some of
// its steps on. sliderPage: how many steps Page Up is.
[[nodiscard]] float sliderAt(const Node* slider, const std::string& value);
[[nodiscard]] std::string sliderValue(const Node* slider, float at);
[[nodiscard]] std::string sliderMoved(const Node* slider, const std::string& value, int steps);
[[nodiscard]] int sliderPage(const Node* slider);
[[nodiscard]] Typed typedInto(const std::string& was, size_t caret, const std::string& now);
// An <option>'s value: its value="" or else its text, whitespace collapsed.
[[nodiscard]] std::string optionValue(const Node* option);
[[nodiscard]] std::string optionLabel(const Node* option);

// A file chosen for an <input type=file>, all of it.
struct ChosenFile {
    std::string name, type;      // "photo.jpg", "image/jpeg" (empty: not known)
    int64_t modified_ms = 0;
    std::shared_ptr<const std::string> bytes;
};
// What such a control says, in the browser's language.
struct FileWords {
    std::string choose = "Choose File", none = "No file chosen", many = "{0} files";
};
FileWords& fileWords();

class FormState {
public:
    // What's in it now: what was typed, or else what the page said.
    [[nodiscard]] std::string value(const Node* control) const;
    [[nodiscard]] bool checked(const Node* control) const;
    // Index into optionsOf(select), or -1 for none.
    [[nodiscard]] int selected(const Node* select) const;
    // Whether this one of its options is chosen (of a list that takes several, any may be),
    // and choosing it, or not.
    [[nodiscard]] bool chosen(const Node* select, const Node* option) const;
    void choose(const Node* select, const Node* option, bool on);

    // The files chosen, and which choosing it was (0: none has been).
    [[nodiscard]] const std::vector<ChosenFile>& files(const Node* control) const;
    [[nodiscard]] uint64_t filesVersion(const Node* control) const;
    void setFiles(const Node* control, std::vector<ChosenFile> files);

    void setValue(const Node* control, std::string value);
    // A checkbox flips; a radio button turns on and its group's others off.
    void activate(const Node* control);
    // A copy of a field has what's in the field.
    void copy(const Node* from, const Node* to);
    // The radio button that's chosen of this one's group, if one is.
    [[nodiscard]] const Node* chosenOf(const Node* radio) const;
    // A script's `checked = x`: a radio turned on still turns its group off.
    void setChecked(const Node* control, bool on);
    void select(const Node* select, int index);
    // Everything in the form back to what the page said.
    void reset(const Node* form);

    // Changed by whoever's at the page, from the first letter on (not by a script): kept over the
    // page's being opened again (formSnapshot).
    void touch(const Node* control) { states_[control].touched = true; }
    [[nodiscard]] bool touched(const Node* control) const;
    // Nothing of it's needed again (its element has gone).
    void forget(const Node* control) { states_.erase(control), selections_.erase(control), slid.erase(control), refused.erase(control); }
    // The page has scripts, which may change fields too. Without, whoever's at it did.
    bool scripted = false;

    // The control being typed into, and where in it (a byte offset into value()).
    const Node* focused = nullptr;
    size_t caret = 0;
    // The selection's other end (a byte offset too): the caret's own when nothing's selected.
    // Whatever moves the caret but to select moves this with it.
    size_t anchor = 0;
    // The keyboard to `control` (or to none): what's selected in the field it leaves is kept, and
    // what was in the one it comes to is there again (its end, if it never had the caret).
    void moveTo(const Node* control);
    struct Selection {
        size_t anchor = 0, caret = 0;   // byte offsets into value()
    };
    // What's selected in a field, with the keyboard or without; none if it never had the caret.
    [[nodiscard]] std::optional<Selection> selection(const Node* field) const;
    void setSelection(const Node* field, Selection s);
    // What the pointer is over, and what it's pressed on: :hover, :active.
    const Node* hovered = nullptr;
    const Node* pressed = nullptr;
    uint64_t version = 0;   // of what's in the controls: each change another
    // Boxes that hide what they've no room for (overflow: hidden) and that a script has scrolled:
    // laid out to scroll, by scripts only. (Only compared: they may be gone.)
    std::unordered_set<const Node*> slid;
    // Those a script called wrong by setCustomValidity: :invalid, whatever they hold.
    std::unordered_set<const Node*> refused;
    // What a form is sent with instead of what's in its fields, its page having had a say in
    // it (`formdata`, a custom element's own value). Of the form that's being sent, till the next.
    struct Entry {
        std::string name, value;
        std::optional<ChosenFile> file;
    };
    const Node* told_form = nullptr;   // (only compared)
    std::vector<Entry> told;

private:
    struct State {
        bool has_value = false;
        std::string value;
        bool has_checked = false;
        bool checked = false;
        int selected = -2;   // -2: as the page said
        bool touched = false;
        std::vector<ChosenFile> files;
        uint64_t files_version = 0;
        std::optional<std::unordered_set<const Node*>> several;   // a list that takes several: those chosen, once that's changed
    };
    std::unordered_map<const Node*, State> states_;
    std::unordered_map<const Node*, Selection> selections_;   // of the fields without the keyboard
};

// What whoever's at the page put in its fields, to be there again when it's opened again: text
// to keep, "" when there's nothing. Never what's secret or what the page asks not to have kept
// (passwords, codes, cards, autocomplete="off"), hidden fields or files. 64 KB at most, and no
// field with more than 16.
[[nodiscard]] std::string formSnapshot(const Node* root, const FormState& forms);
// ... and put back, each where the same field is, as the page had it then, and nobody has
// touched it yet. No script is told. What isn't a snapshot does nothing. May be done again once
// a page's scripts have made more fields.
void restoreFormSnapshot(const Node* root, FormState& forms, std::string_view snapshot);
inline constexpr size_t kMaxSnapshotBytes = 64 << 10, kMaxSnapshotField = 16 << 10;

struct FormSubmission {
    std::string url;   // where to go: for GET, with the data as its query
    bool post = false;
    std::string content_type;
    std::string body;
};

// What submitting `form` with `submitter` (a submit button, or null) does; nothing if
// the page can't be submitted this way (a dialog method, an unusable address).
// `charset`: the page's encoding (empty: UTF-8); the form's accept-charset can say otherwise.
[[nodiscard]] std::optional<FormSubmission> submitForm(const Node* form, const Node* submitter, const FormState& state,
                                                       const std::string& document_url, const std::string& charset = {});
// The submit button Enter in a field uses: the form's first, if any.
[[nodiscard]] const Node* defaultButton(const Node* form);
// Whether Enter in a field may submit a form without a submit button: only when it
// has a single field that takes typing (the spec's rule).
[[nodiscard]] bool implicitSubmissionAllowed(const Node* form);

// application/x-www-form-urlencoded, as the URL standard writes it.
[[nodiscard]] std::string urlEncodeForm(const std::vector<std::pair<std::string, std::string>>& entries);

// Limits a page can't push past.
inline constexpr size_t kMaxFormEntries = 10'000;
inline constexpr size_t kMaxFieldBytes = 1 << 20;
// What the user has typed or pasted (it ends at `caret`), as much of it as the field's maxlength
// has room for. (What was there stays, and a page's script may put in more.)
void keepToLimit(const Node* control, const std::string& was, std::string& now, size_t& caret);

}  // namespace fbx::xweb
