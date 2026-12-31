// Form controls' state and form submission, after the HTML standard's "constructing
// the entry list" and "form submission algorithm", less what needs scripts or files.

#include "xweb/forms.h"

#include <atomic>
#include <cstdio>
#include <chrono>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <random>

#include <unordered_map>
#include <unordered_set>

#include "js/regexp.h"
#include "xweb/encoding.h"
#include "xweb/js.h"
#include "xweb/url.h"

namespace fbx::xweb {

namespace {

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string attrOr(const Node* n, std::string_view name, std::string fallback = {}) {
    const std::string* v = n->attr(name);
    return v ? *v : fallback;
}

const Node* topOf(const Node* n) {
    while (n->parent) n = n->parent;
    return n;
}

// Every element in tree order, through templates' contents too no: they aren't rendered.
template <typename F>
void eachElement(const Node* root, F f) {
    std::vector<const Node*> todo{root};
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (n->isElement() && !f(n)) return;
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
    }
}

const Node* byId(const Node* root, const std::string& id) {
    const Node* found = nullptr;
    eachElement(root, [&](const Node* n) {
        const std::string* v = n->attr("id");
        if (v && *v == id) {
            found = n;
            return false;
        }
        return true;
    });
    return found;
}

std::string collapse(const std::string& s) {
    std::string out;
    bool space = false;
    for (char c : s) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') {
            space = !out.empty();
            continue;
        }
        if (space) out += ' ';
        space = false;
        out += c;
    }
    return out;
}

std::string crlf(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\r') {
            out += "\r\n";
            if (i + 1 < s.size() && s[i + 1] == '\n') ++i;
        } else if (s[i] == '\n') {
            out += "\r\n";
        } else {
            out += s[i];
        }
    }
    return out;
}

bool isListed(const Node* n) {
    return n->isHtml("input") || n->isHtml("select") || n->isHtml("textarea") || n->isHtml("button");
}

}  // namespace

std::vector<const Node*> controlsOf(const Node* form) {
    std::vector<const Node*> out;
    eachElement(topOf(form), [&](const Node* n) {
        if (isListed(n) && formOwner(n) == form) out.push_back(n);
        return out.size() < kMaxFormEntries;
    });
    return out;
}

bool isSubmitButton(ControlKind k) { return k == ControlKind::Submit || k == ControlKind::Image; }

bool placeholderShown(const Node* control, const FormState* forms) {
    if (!control || !isTypedInto(controlKind(control))) return false;
    const std::string* placeholder = control->attr("placeholder");
    if (!placeholder || placeholder->empty()) return false;
    if (forms) return forms->value(control).empty();
    if (control->isHtml("textarea")) return control->textContent().empty();
    const std::string* value = control->attr("value");
    return !value || value->empty();
}

ControlKind controlKind(const Node* n) {
    if (!n || !n->isElement() || n->ns != Namespace::Html) return ControlKind::None;
    if (n->name == "textarea") return ControlKind::TextArea;
    if (n->name == "select") return ControlKind::Select;
    if (n->name == "button") {
        const std::string t = lower(attrOr(n, "type"));
        if (t == "reset") return ControlKind::Reset;
        if (t == "button") return ControlKind::Button;
        // (One that opens or closes something sends no form, unless it says it does.)
        if (t != "submit" && (n->attr("commandfor") || n->attr("command"))) return ControlKind::Button;
        return ControlKind::Submit;
    }
    if (n->name != "input") return ControlKind::None;
    const std::string t = lower(attrOr(n, "type"));
    if (t == "password") return ControlKind::Password;
    if (t == "checkbox") return ControlKind::Checkbox;
    if (t == "radio") return ControlKind::Radio;
    if (t == "submit") return ControlKind::Submit;
    if (t == "image") return ControlKind::Image;
    if (t == "reset") return ControlKind::Reset;
    if (t == "button") return ControlKind::Button;
    if (t == "range") return ControlKind::Range;
    if (t == "color") return ControlKind::Color;
    if (t == "hidden") return ControlKind::Hidden;
    if (t == "file") return ControlKind::File;
    return ControlKind::Text;
}

bool isDisabled(const Node* control) {
    if (control->attr("disabled")) return true;
    const Node* child = control;
    for (const Node* p = control->parent; p; child = p, p = p->parent) {
        if (!p->isHtml("fieldset") || !p->attr("disabled")) continue;
        // Its first legend's contents stay usable.
        const Node* first_legend = nullptr;
        for (const Node* c : p->children)
            if (c->isHtml("legend")) {
                first_legend = c;
                break;
            }
        if (child != first_legend) return true;
    }
    return false;
}

bool isFormNumber(std::string_view text) {
    size_t i = 0;
    const auto digits = [&] {
        const size_t from = i;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') ++i;
        return i - from;
    };
    if (i < text.size() && text[i] == '-') ++i;
    const size_t whole = digits();
    if (i < text.size() && text[i] == '.') {
        ++i;
        if (!digits()) return false;
    } else if (!whole) {
        return false;
    }
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
        ++i;
        if (i < text.size() && (text[i] == '-' || text[i] == '+')) ++i;
        if (!digits()) return false;
    }
    return i == text.size();
}

static std::optional<double> numberOf(const std::string* text) {
    if (!text || text->empty()) return std::nullopt;
    char* end = nullptr;
    const double v = std::strtod(text->c_str(), &end);
    return end == text->c_str() + text->size() && std::isfinite(v) ? std::optional(v) : std::nullopt;
}

// Whether what's typed follows a field's pattern, which is a script's regular expression
// for all of it. One that isn't any, or that takes too long, refuses nothing.
static bool followsPattern(const std::string& pattern, const std::string& value) {
    // (Asked for each rule that has :invalid: what it was, kept.)
    static thread_local std::unordered_map<std::string, bool> said;
    const std::string key = pattern + '\0' + value;
    if (const auto it = said.find(key); it != said.end()) return it->second;
    static thread_local js::Runtime* const rt = new js::Runtime;   // (for its budget of steps alone; never any page's)
    bool follows = true;
    std::string error;
    const std::u16string whole = u"^(?:" + js::utf16(pattern) + u")$";
    js::regex::Flags flags;
    flags.unicode_sets = true;
    auto program = js::regex::compile(whole, flags, error);
    if (!program) flags.unicode_sets = false, flags.unicode = true, program = js::regex::compile(whole, flags, error);
    if (program) {
        std::vector<int> caps;
        rt->setStepBudget(2'000'000);
        try {
            follows = js::regex::exec(*rt, *program, js::utf16(value), 0, false, caps);
        } catch (...) {   // (too much of it)
        }
    }
    if (said.size() >= 256) said.clear();
    said.emplace(key, follows);
    return follows;
}

// Whether what's in it now is refused: nothing where something's required, not a number, or
// one that's too small, too large or between steps, not an email address or a URL.
static bool controlInvalid(const Node* el, ControlKind k, const std::string& type, const FormState* forms) {
    const auto on = [&](const Node* c) { return forms ? forms->checked(c) : c->attr("checked") != nullptr; };
    const bool required = el->attr("required") != nullptr;
    if (k == ControlKind::Checkbox) return required && !on(el);
    if (k == ControlKind::Radio) {
        if (!required || on(el)) return false;
        const std::string* name = el->attr("name");
        if (!name || name->empty()) return true;
        const Node* owner = formOwner(el);
        std::vector<const Node*> todo{owner ? owner : topOf(el)};
        while (!todo.empty()) {
            const Node* n = todo.back();
            todo.pop_back();
            if (controlKind(n) == ControlKind::Radio && on(n))
                if (const std::string* its = n->attr("name"); its && *its == *name && formOwner(n) == owner) return false;
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
        return true;
    }
    std::string value;
    if (forms) value = forms->value(el);
    else if (const std::string* v = el->attr("value")) value = *v;
    if (k == ControlKind::Select) {
        const int at = forms ? forms->selected(el) : 0;
        const auto options = optionsOf(el);
        value = at >= 0 && static_cast<size_t>(at) < options.size() ? optionValue(options[static_cast<size_t>(at)]) : std::string{};
    }
    if (value.empty()) return required;
    const bool text = k == ControlKind::TextArea || type.empty() || type == "text" || type == "search" || type == "url" || type == "tel" || type == "email" || type == "password";
    if (text) {
        if (const auto least = numberOf(el->attr("minlength")); least && *least > 0 && static_cast<double>(js::utf16(value).size()) < *least) return true;
        if (const std::string* pattern = k == ControlKind::TextArea ? nullptr : el->attr("pattern"); pattern && !followsPattern(*pattern, value)) return true;
    }
    if (type == "date" || type == "month" || type == "week" || type == "time" || type == "datetime-local") {
        // (Written so that the earlier comes first: 2026-01-31, 2026-W05, 09:30.)
        const std::string *lo = el->attr("min"), *hi = el->attr("max");
        return (lo && !lo->empty() && value < *lo) || (hi && !hi->empty() && value > *hi);
    }
    if (type == "number" || type == "range") {
        const auto n = numberOf(&value), lo = numberOf(el->attr("min")), hi = numberOf(el->attr("max"));
        if (!n || (lo && *n < *lo) || (hi && *n > *hi)) return true;
        const std::string* step = el->attr("step");
        if (step && lower(*step) == "any") return false;
        const auto given = numberOf(step), from = lo ? lo : numberOf(el->attr("value"));
        const double steps = (*n - from.value_or(0)) / (given && *given > 0 ? *given : 1);
        return std::abs(steps - std::round(steps)) > 1e-7;
    }
    if (type == "email") {
        const auto wrong = [](std::string_view one) {
            while (!one.empty() && (one.front() == ' ' || one.front() == '\t')) one.remove_prefix(1);
            while (!one.empty() && (one.back() == ' ' || one.back() == '\t')) one.remove_suffix(1);
            const size_t at = one.find('@');
            return at == 0 || at == std::string_view::npos || at + 1 == one.size() || one.find('@', at + 1) != std::string_view::npos ||
                   one.find_first_of(" \t") != std::string_view::npos;
        };
        if (!el->attr("multiple")) return wrong(value);
        for (size_t from = 0; from <= value.size();) {   // (several, with commas)
            const size_t comma = std::min(value.find(',', from), value.size());
            if (wrong(std::string_view(value).substr(from, comma - from))) return true;
            from = comma + 1;
        }
        return false;
    }
    if (type == "url") return parseUrl(value).scheme.empty();
    return false;
}

static std::atomic<bool> asked_answered{false};
bool answersMatter() { return asked_answered.load(std::memory_order_relaxed); }

std::optional<bool> controlState(std::string_view n, const Node* el, const FormState* forms) {
    static constexpr std::string_view kNames[] = {"required", "optional", "valid", "invalid", "in-range", "out-of-range", "read-only", "read-write", "disabled", "enabled", "indeterminate", "default", "user-valid", "user-invalid"};
    if (std::ranges::find(kNames, n) == std::end(kNames)) return std::nullopt;
    const ControlKind k = controlKind(el);
    if (n.starts_with("user-")) {   // (nothing said of a field not come to yet)
        if (!answersMatter()) asked_answered.store(true, std::memory_order_relaxed);
        return el->answered && k != ControlKind::None && controlState(n.substr(5), el, forms).value_or(false);
    }
    if (n == "disabled" || n == "enabled") {
        const bool off = el->attr("disabled") || (k != ControlKind::None && isDisabled(el));
        return n == "disabled" ? off : !off && (k != ControlKind::None || el->isHtml("fieldset") || el->isHtml("option") || el->isHtml("optgroup"));
    }
    if (n == "indeterminate") {
        if (k == ControlKind::Checkbox) return el->mixed;
        if (k == ControlKind::Radio) return forms ? !forms->chosenOf(el) : !el->attr("checked");
        return el->isHtml("progress") && !el->attr("value");
    }
    if (n == "default" && isSubmitButton(k)) {   // (what Enter in one of its fields presses)
        const Node* form = formOwner(el);
        return form && defaultButton(form) == el;
    }
    if (n == "default")   // (as the page has them, whatever's been chosen since)
        return k == ControlKind::Checkbox || k == ControlKind::Radio ? el->attr("checked") != nullptr : el->isHtml("option") && el->attr("selected");
    std::string type;
    if (el->isHtml("input"))
        if (const std::string* t = el->attr("type")) type = lower(*t);
    const bool typed = isTypedInto(k);
    if (n == "read-only" || n == "read-write") {
        bool write = typed && !el->attr("readonly") && !isDisabled(el);
        if (k == ControlKind::None)
            for (const Node* p = el; p && p->isElement(); p = p->parent)
                if (const std::string* e = p->attr("contenteditable")) {
                    write = lower(*e) != "false";
                    break;
                }
        return write == (n == "read-write");
    }
    // (Controls that take a value.)
    const bool takes = typed || k == ControlKind::Select || k == ControlKind::Checkbox || k == ControlKind::Radio || k == ControlKind::File || type == "range" || type == "color";
    if (n == "required" || n == "optional") return takes && (el->attr("required") != nullptr) == (n == "required");
    if (n == "valid" || n == "invalid") {
        if (el->isHtml("form") || el->isHtml("fieldset")) {
            bool bad = false;
            std::vector<const Node*> todo(el->children.begin(), el->children.end());
            while (!todo.empty() && !bad) {
                const Node* c = todo.back();
                todo.pop_back();
                if (controlKind(c) != ControlKind::None) bad = controlState("invalid", c, forms).value_or(false);
                else todo.insert(todo.end(), c->children.begin(), c->children.end());
            }
            return bad == (n == "invalid");
        }
        if ((!takes && k != ControlKind::Submit) || isDisabled(el) || (typed && el->attr("readonly"))) return false;   // (never checked: neither)
        return ((takes && controlInvalid(el, k, type, forms)) || (forms && forms->refused.contains(el))) == (n == "invalid");
    }
    if ((type != "number" && type != "range") || (!el->attr("min") && !el->attr("max")) || isDisabled(el)) return false;
    const std::string now = forms ? forms->value(el) : el->attr("value") ? *el->attr("value") : std::string{};
    const auto v = numberOf(&now), lo = numberOf(el->attr("min")), hi = numberOf(el->attr("max"));
    return (v && ((lo && *v < *lo) || (hi && *v > *hi))) == (n == "out-of-range");
}

const Node* formOwner(const Node* control) {
    if (!control) return nullptr;
    if (const std::string* id = control->attr("form")) {
        const Node* f = byId(topOf(control), *id);
        return f && f->isHtml("form") ? f : nullptr;
    }
    for (const Node* p = control->parent; p; p = p->parent)
        if (p->isHtml("form")) return p;
    return nullptr;
}

std::vector<const Node*> optionsOf(const Node* select) {
    std::vector<const Node*> out;
    if (!select) return out;
    for (const Node* c : select->children) {
        if (c->isHtml("option")) out.push_back(c);
        else if (c->isHtml("optgroup"))
            for (const Node* o : c->children)
                if (o->isHtml("option")) out.push_back(o);
        if (out.size() >= kMaxFormEntries) break;
    }
    return out;
}

const Node* labelledControl(const Node* label) {
    if (!label || !label->isHtml("label")) return nullptr;
    if (const std::string* f = label->attr("for")) {
        const Node* target = byId(topOf(label), *f);
        return target && controlKind(target) != ControlKind::None ? target : nullptr;
    }
    const Node* found = nullptr;
    eachElement(label, [&](const Node* n) {
        if (n != label && controlKind(n) != ControlKind::None && controlKind(n) != ControlKind::Hidden) {
            found = n;
            return false;
        }
        return true;
    });
    return found;
}

Typed typedInto(const std::string& was, size_t caret, const std::string& now) {
    const size_t less = std::min(was.size(), now.size());
    size_t head = 0, tail = 0;
    while (head < less && was[head] == now[head]) ++head;
    while (tail < less - head && was[was.size() - 1 - tail] == now[now.size() - 1 - tail]) ++tail;
    // (Whole characters: two may begin or end with the same bytes.)
    const auto inside = [](const std::string& s, size_t at) { return at < s.size() && (static_cast<unsigned char>(s[at]) & 0xC0) == 0x80; };
    while (head > 0 && (inside(was, head) || inside(now, head))) --head;
    while (tail > 0 && (inside(was, was.size() - tail) || inside(now, now.size() - tail))) --tail;
    std::string put = now.substr(head, now.size() - tail - head);
    if (put.empty()) return {caret > head ? "deleteContentBackward" : "deleteContentForward", {}};
    if (put == "\n") return {"insertLineBreak", {}};
    return {"insertText", std::move(put)};
}

std::string optionValue(const Node* option) {
    if (const std::string* v = option->attr("value")) return *v;
    return collapse(option->textContent());
}

std::string optionLabel(const Node* option) {
    if (const std::string* v = option->attr("label"); v && !v->empty()) return *v;
    return collapse(option->textContent());
}

// ── State ─────────────────────────────────────────────────────────────────────

FileWords& fileWords() {
    static FileWords words;
    return words;
}

const std::vector<ChosenFile>& FormState::files(const Node* control) const {
    static const std::vector<ChosenFile> none;
    const auto it = states_.find(control);
    return it == states_.end() ? none : it->second.files;
}
uint64_t FormState::filesVersion(const Node* control) const {
    const auto it = states_.find(control);
    return it == states_.end() ? 0 : it->second.files_version;
}
void FormState::setFiles(const Node* control, std::vector<ChosenFile> files) {
    State& s = states_[control];
    s.files = std::move(files);
    s.files_version = ++version;
}

std::string FormState::value(const Node* control) const {
    // (Never where it is on the disk: what every browser says instead.)
    if (controlKind(control) == ControlKind::File) return files(control).empty() ? std::string{} : "C:\\fakepath\\" + files(control)[0].name;
    if (const auto it = states_.find(control); it != states_.end() && it->second.has_value) return it->second.value;
    if (controlKind(control) == ControlKind::TextArea) {
        std::string t = control->textContent();
        return t.size() > kMaxFieldBytes ? t.substr(0, kMaxFieldBytes) : t;
    }
    return fieldValue(control, attrOr(control, "value"));
}

std::string fieldValue(const Node* control, std::string v) {
    if (!control->isHtml("input")) return v;
    const std::string* given = control->attr("type");
    if (!given) return v;
    const std::string type = lower(*given);
    if (type == "email" || type == "url") {
        const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; };
        while (!v.empty() && space(v.back())) v.pop_back();
        v.erase(0, static_cast<size_t>(std::find_if_not(v.begin(), v.end(), space) - v.begin()));
        return v;
    }
    if (type == "number") return v.empty() || isFormNumber(v) ? v : std::string{};
    if (type == "range") {
        const double lo = numberOf(control->attr("min")).value_or(0), hi = numberOf(control->attr("max")).value_or(100);
        const std::optional<double> own = isFormNumber(v) ? numberOf(&v) : std::nullopt;
        double at = std::max(lo, std::min(own.value_or(hi < lo ? lo : lo + (hi - lo) / 2), hi));
        const std::string* step = control->attr("step");
        if (!step || lower(*step) != "any") {
            const double wide = numberOf(step).value_or(1), by = wide > 0 ? wide : 1;
            at = lo + std::floor((at - lo) / by + 0.5) * by;
            if (at > hi && hi >= lo) at -= by;
        }
        if (own && *own == at) return v;
        char out[32];
        std::snprintf(out, sizeof(out), "%.10g", at);
        return out;
    }
    if (type == "color") {
        v = lower(v);
        const bool color = v.size() == 7 && v[0] == '#' && std::all_of(v.begin() + 1, v.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)); });
        return color ? v : "#000000";
    }
    const bool date = type == "date", local = type == "datetime-local";
    if (!v.empty() && (date || local || type == "month" || type == "week" || type == "time")) {
        // Digits where there are to be some, and then whether there's such a day or hour.
        const auto like = [](std::string_view s, std::string_view as) {
            return s.size() == as.size() && std::equal(s.begin(), s.end(), as.begin(), [](char c, char a) { return a == '0' ? c >= '0' && c <= '9' : c == a; });
        };
        const auto number = [](std::string_view s) { int n = 0; for (char c : s) n = n * 10 + (c - '0'); return n; };
        const auto time = [&](std::string_view s) {
            if (s.size() > 8 && s.size() <= 12 && s[8] == '.' && std::all_of(s.begin() + 9, s.end(), [](char c) { return c >= '0' && c <= '9'; })) s = s.substr(0, 8);
            return (like(s, "00:00") || like(s, "00:00:00")) && number(s.substr(0, 2)) < 24 && number(s.substr(3, 2)) < 60 && (s.size() == 5 || number(s.substr(6)) < 60);
        };
        const auto day = [&](std::string_view s) {
            if (!like(s, "0000-00-00")) return false;
            const std::chrono::year_month_day d{std::chrono::year(number(s.substr(0, 4))), std::chrono::month(static_cast<unsigned>(number(s.substr(5, 2)))), std::chrono::day(static_cast<unsigned>(number(s.substr(8))))};
            return d.ok() && number(s.substr(0, 4)) > 0;
        };
        const std::string_view s = v;
        const bool right = date              ? day(s)
                           : local           ? s.size() > 11 && (s[10] == 'T' || s[10] == ' ') && day(s.substr(0, 10)) && time(s.substr(11))
                           : type == "time"  ? time(s)
                           : type == "month" ? s.size() == 7 && day(v + "-01")
                                             : like(s, "0000-W00") && number(s.substr(6)) >= 1 && number(s.substr(6)) <= 53;
        if (!right) return {};
        if (local) v[10] = 'T';
    }
    return v;
}

namespace {
struct Ends { double lo, hi; };
Ends endsOf(const Node* slider) {
    const double lo = numberOf(slider->attr("min")).value_or(0);
    return {lo, std::max(lo, numberOf(slider->attr("max")).value_or(100))};
}
std::string numberText(double n) {
    char out[32];
    std::snprintf(out, sizeof(out), "%.10g", n);
    return out;
}
}  // namespace

float sliderAt(const Node* slider, const std::string& value) {
    const auto [lo, hi] = endsOf(slider);
    return hi > lo ? static_cast<float>(std::clamp((numberOf(&value).value_or(lo) - lo) / (hi - lo), 0.0, 1.0)) : 0.0f;
}

std::string sliderValue(const Node* slider, float at) {
    const auto [lo, hi] = endsOf(slider);
    return fieldValue(slider, numberText(lo + (hi - lo) * std::clamp(at, 0.0f, 1.0f)));
}

std::string sliderMoved(const Node* slider, const std::string& value, int steps) {
    const auto [lo, hi] = endsOf(slider);
    const std::string* step = slider->attr("step");
    const bool any = step && lower(*step) == "any";
    const double given = any ? 0 : numberOf(step).value_or(1), by = any ? (hi - lo) / 100 : given > 0 ? given : 1;
    return fieldValue(slider, numberText(std::clamp(numberOf(&value).value_or(lo) + by * steps, lo, hi)));
}

int sliderPage(const Node* slider) {
    const auto [lo, hi] = endsOf(slider);
    const std::string* step = slider->attr("step");
    if (step && lower(*step) == "any") return 10;
    const double given = numberOf(step).value_or(1), by = given > 0 ? given : 1;
    return static_cast<int>(std::clamp((hi - lo) / 10 / by, 1.0, 1e6));
}

void FormState::copy(const Node* from, const Node* to) {
    const auto it = states_.find(from);
    if (it == states_.end() || !(from->isHtml("input") || from->isHtml("textarea"))) return;
    State made;
    made.has_value = it->second.has_value;
    made.value = it->second.value;
    made.has_checked = it->second.has_checked;
    made.checked = it->second.checked;
    states_[to] = std::move(made);
}

bool FormState::checked(const Node* control) const {
    if (const auto it = states_.find(control); it != states_.end() && it->second.has_checked) return it->second.checked;
    return control->attr("checked") != nullptr;
}

int FormState::selected(const Node* select) const {
    const std::vector<const Node*> options = optionsOf(select);
    if (select->attr("multiple")) {   // (the first of them)
        for (size_t i = 0; i < options.size(); ++i)
            if (chosen(select, options[i])) return static_cast<int>(i);
        return -1;
    }
    if (const auto it = states_.find(select); it != states_.end() && it->second.selected != -2)
        return it->second.selected < static_cast<int>(options.size()) ? it->second.selected : -1;
    int pick = -1;
    for (size_t i = 0; i < options.size(); ++i)
        if (options[i]->attr("selected")) pick = static_cast<int>(i);
    if (pick < 0) {
        // A drop-down always shows something: the first option that isn't disabled.
        for (size_t i = 0; i < options.size(); ++i)
            if (!options[i]->attr("disabled")) return static_cast<int>(i);
    }
    return pick;
}

void keepToLimit(const Node* control, const std::string& was, std::string& now, size_t& caret) {
    const std::string* ml = control->attr("maxlength");
    if (!ml) return;
    char* end = nullptr;
    const long most = std::strtol(ml->c_str(), &end, 10);
    if (end == ml->c_str() || most < 0) return;
    // As scripts count: UTF-16 (4 bytes here are two of them).
    const auto units = [](std::string_view t) {
        size_t n = 0;
        for (const char c : t) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80 ? (static_cast<unsigned char>(c) >= 0xF0 ? 2 : 1) : 0;
        return n;
    };
    const size_t had = units(was), has = units(now), limit = static_cast<size_t>(most);
    if (has <= had || has <= limit) return;
    size_t from = caret = std::min(caret, now.size());
    for (size_t over = std::min(has - had, has - limit), out = 0; out < over && from > 0; out += static_cast<unsigned char>(now[from]) >= 0xF0 ? 2 : 1)
        do --from; while (from > 0 && (static_cast<unsigned char>(now[from]) & 0xC0) == 0x80);
    now.erase(from, caret - from);
    caret = from;
}

void FormState::setValue(const Node* control, std::string value) {
    ++version;
    if (value.size() > kMaxFieldBytes) value.resize(kMaxFieldBytes);
    if (controlKind(control) != ControlKind::TextArea) value.erase(std::remove_if(value.begin(), value.end(), [](char c) { return c == '\n' || c == '\r'; }), value.end());
    else if (value.contains('\r')) {   // (a line's end is one character there)
        std::string lines;
        for (size_t i = 0; i < value.size(); ++i)
            if (value[i] != '\r') lines += value[i];
            else if (i + 1 >= value.size() || value[i + 1] != '\n') lines += '\n';
        value = std::move(lines);
    }
    State& s = states_[control];
    s.has_value = true;
    s.value = std::move(value);
}

void FormState::activate(const Node* control) {
    ++version;
    const ControlKind k = controlKind(control);
    if (k == ControlKind::Checkbox) {
        const bool now = !checked(control);
        State& s = states_[control];
        s.has_checked = true;
        s.checked = now;
        return;
    }
    if (k != ControlKind::Radio) return;
    const std::string name = attrOr(control, "name");
    const Node* form = formOwner(control);
    if (!name.empty()) {
        eachElement(topOf(control), [&](const Node* n) {
            if (n != control && controlKind(n) == ControlKind::Radio && attrOr(n, "name") == name && formOwner(n) == form) {
                State& o = states_[n];
                o.has_checked = true;
                o.checked = false;
            }
            return true;
        });
    }
    State& s = states_[control];
    s.has_checked = true;
    s.checked = true;
}

const Node* FormState::chosenOf(const Node* radio) const {
    if (checked(radio)) return radio;
    const std::string name = attrOr(radio, "name");
    if (name.empty()) return nullptr;
    const Node* form = formOwner(radio);
    const Node* found = nullptr;
    eachElement(topOf(radio), [&](const Node* n) {
        if (controlKind(n) == ControlKind::Radio && attrOr(n, "name") == name && formOwner(n) == form && checked(n)) found = n;
        return !found;
    });
    return found;
}

void FormState::setChecked(const Node* control, bool on) {
    ++version;
    if (on && controlKind(control) == ControlKind::Radio) {
        if (!checked(control)) activate(control);
        return;
    }
    State& st = states_[control];
    st.has_checked = true;
    st.checked = on;
}

bool FormState::chosen(const Node* select, const Node* option) const {
    if (!select->attr("multiple")) {
        const int i = selected(select);
        return i >= 0 && optionsOf(select)[static_cast<size_t>(i)] == option;
    }
    const auto it = states_.find(select);
    return it != states_.end() && it->second.several ? it->second.several->contains(option) : option->attr("selected") != nullptr;
}

void FormState::choose(const Node* select, const Node* option, bool on) {
    const std::vector<const Node*> options = optionsOf(select);
    if (!select->attr("multiple")) {
        const auto at = std::find(options.begin(), options.end(), option);
        if (on && at != options.end()) this->select(select, static_cast<int>(at - options.begin()));
        else if (!on && chosen(select, option)) this->select(select, -1);
        return;
    }
    ++version;
    std::unordered_set<const Node*> now;
    for (const Node* o : options)
        if (o == option ? on : chosen(select, o)) now.insert(o);
    states_[select].several = std::move(now);
}

void FormState::select(const Node* select, int index) {
    ++version;
    const std::vector<const Node*> options = optionsOf(select);
    const int count = static_cast<int>(options.size());
    if (select->attr("multiple")) {   // that one alone
        auto& several = states_[select].several.emplace();
        if (index >= 0 && index < count) several.insert(options[static_cast<size_t>(index)]);
        return;
    }
    states_[select].selected = index >= 0 && index < count ? index : -1;
}

void FormState::reset(const Node* form) {
    ++version;
    for (const Node* c : controlsOf(form)) {
        states_.erase(c);
        selections_.erase(c);
        const_cast<Node*>(c)->answered = false;
    }
    if (focused && formOwner(focused) == form) anchor = caret = value(focused).size();
}

void FormState::moveTo(const Node* control) {
    if (focused && isTypedInto(controlKind(focused))) selections_[focused] = {anchor, caret};
    focused = control;
    anchor = caret = 0;
    if (!control || !isTypedInto(controlKind(control))) return;
    const size_t end = value(control).size();
    anchor = caret = end;
    if (const auto it = selections_.find(control); it != selections_.end()) {
        anchor = std::min(it->second.anchor, end);
        caret = std::min(it->second.caret, end);
        selections_.erase(it);
    }
}

std::optional<FormState::Selection> FormState::selection(const Node* field) const {
    Selection s{anchor, caret};
    if (focused != field) {
        const auto it = selections_.find(field);
        if (it == selections_.end()) return std::nullopt;
        s = it->second;
    }
    const size_t end = value(field).size();
    return Selection{std::min(s.anchor, end), std::min(s.caret, end)};
}

void FormState::setSelection(const Node* field, Selection s) {
    if (focused != field) {
        selections_[field] = s;
        return;
    }
    anchor = s.anchor;
    caret = s.caret;
}

// ── Submission ────────────────────────────────────────────────────────────────

std::string urlEncodeForm(const std::vector<std::pair<std::string, std::string>>& entries) {
    static const char* hex = "0123456789ABCDEF";
    const auto encode = [&](const std::string& s, std::string& out) {
        for (unsigned char c : s) {
            if (std::isalnum(c) || c == '*' || c == '-' || c == '.' || c == '_') out += static_cast<char>(c);
            else if (c == ' ') out += '+';
            else {
                out += '%';
                out += hex[c >> 4];
                out += hex[c & 15];
            }
        }
    };
    std::string out;
    for (const auto& [name, value] : entries) {
        if (!out.empty()) out += '&';
        encode(name, out);
        out += '=';
        encode(value, out);
    }
    return out;
}

const Node* defaultButton(const Node* form) {
    for (const Node* c : controlsOf(form))
        if (isSubmitButton(controlKind(c))) return c;
    return nullptr;
}

bool implicitSubmissionAllowed(const Node* form) {
    int fields = 0;
    for (const Node* c : controlsOf(form)) {
        const ControlKind k = controlKind(c);
        if (k == ControlKind::Text || k == ControlKind::Password) ++fields;
    }
    return fields == 1;
}

std::optional<FormSubmission> submitForm(const Node* form, const Node* submitter, const FormState& state, const std::string& document_url,
                                         const std::string& charset) {
    if (!form || !form->isHtml("form")) return std::nullopt;
    const auto setting = [&](std::string_view on_button, std::string_view on_form) {
        if (submitter && controlKind(submitter) != ControlKind::None)
            if (const std::string* v = submitter->attr(on_button)) return *v;
        return attrOr(form, on_form);
    };
    const std::string method = lower(setting("formmethod", "method"));
    if (method == "dialog") return std::nullopt;
    const bool post = method == "post";
    std::string enctype = lower(setting("formenctype", "enctype"));
    if (enctype != "multipart/form-data" && enctype != "text/plain") enctype = "application/x-www-form-urlencoded";
    const std::string action_attr = setting("formaction", "action");
    std::string action = action_attr.empty() ? document_url : resolveUrl(document_url, action_attr);
    const Url target = parseUrl(action);
    if (target.scheme != "http" && target.scheme != "https" && target.scheme != "file") return std::nullopt;

    // In the encoding the form asks for (accept-charset's first we know) or else the page's:
    // a search on an EUC-KR site (yes24) expects EUC-KR.
    bool euc_kr = isEucKrLabel(charset);
    if (const std::string* accept = form->attr("accept-charset")) {
        std::string word;
        for (size_t i = 0; i <= accept->size(); ++i) {
            if (i == accept->size() || (*accept)[i] == ' ' || (*accept)[i] == ',') {
                if (lower(word) == "utf-8") { euc_kr = false; break; }
                if (isEucKrLabel(word)) { euc_kr = true; break; }
                word.clear();
            } else {
                word += (*accept)[i];
            }
        }
    }
    // The entry list.
    std::vector<std::pair<std::string, std::string>> entries;
    std::unordered_map<size_t, const ChosenFile*> file_at;   // those of them that are files
    size_t bytes = 0;
    const auto add = [&](std::string name, std::string value) {
        if (entries.size() >= kMaxFormEntries || bytes > 16 * kMaxFieldBytes) return;
        bytes += name.size() + value.size();
        entries.emplace_back(crlf(name), crlf(value));
    };
    const bool told = state.told_form == form;
    if (told)
        for (const FormState::Entry& e : state.told) {
            const size_t at = entries.size();
            add(e.name, e.file ? e.file->name : e.value.empty() && lower(e.name) == "_charset_" ? (euc_kr ? "EUC-KR" : "UTF-8") : e.value);
            if (e.file && entries.size() > at) file_at[at] = &*e.file;
        }
    for (const Node* c : told ? std::vector<const Node*>{} : controlsOf(form)) {
        const ControlKind k = controlKind(c);
        if (isDisabled(c)) continue;
        if ((k == ControlKind::Submit || k == ControlKind::Image) && c != submitter) continue;
        if (k == ControlKind::Reset || k == ControlKind::Button) continue;
        if ((k == ControlKind::Checkbox || k == ControlKind::Radio) && !state.checked(c)) continue;
        const std::string name = attrOr(c, "name");
        if (k == ControlKind::Image) {
            // Where it was clicked: we don't say, so the top left.
            const std::string prefix = name.empty() ? "" : name + ".";
            add(prefix + "x", "0");
            add(prefix + "y", "0");
            continue;
        }
        if (name.empty()) continue;
        if (k == ControlKind::Select) {
            const std::vector<const Node*> options = optionsOf(c);
            if (c->attr("multiple")) {
                for (const Node* o : options)
                    if (state.chosen(c, o) && !o->attr("disabled")) add(name, optionValue(o));
            } else if (const int i = state.selected(c); i >= 0 && !options[static_cast<size_t>(i)]->attr("disabled")) {
                add(name, optionValue(options[static_cast<size_t>(i)]));
            }
            continue;
        }
        if (k == ControlKind::File) {
            static const ChosenFile kNone;                      // (none chosen: one with no name)
            const auto one = [&](const ChosenFile& f) {
                const size_t at = entries.size();
                add(name, f.name);
                if (entries.size() > at) file_at[at] = &f;
            };
            if (state.files(c).empty()) one(kNone);
            else for (const ChosenFile& f : state.files(c)) one(f);
            continue;
        }
        if (k == ControlKind::Checkbox || k == ControlKind::Radio) {
            add(name, attrOr(c, "value", "on"));
            continue;
        }
        if (k == ControlKind::Hidden && lower(name) == "_charset_") {
            add(name, euc_kr ? "EUC-KR" : "UTF-8");
            continue;
        }
        add(name, state.value(c));
    }

    if (euc_kr && enctype != "multipart/form-data")
        for (auto& [n, v] : entries) {
            n = utf8ToEucKr(n);
            v = utf8ToEucKr(v);
        }
    FormSubmission out;
    out.post = post && target.scheme != "file";
    if (!post) {
        Url u = target;
        u.query = urlEncodeForm(entries);
        u.has_query = true;
        out.url = u.toString();
        return out;
    }
    out.url = action;
    if (enctype == "application/x-www-form-urlencoded") {
        out.content_type = enctype;
        out.body = urlEncodeForm(entries);
    } else if (enctype == "text/plain") {
        out.content_type = "text/plain;charset=UTF-8";
        for (const auto& [n, v] : entries) out.body += n + "=" + v + "\r\n";
    } else {
        std::random_device rd;
        std::mt19937_64 rng(rd());
        static const char* hex = "0123456789abcdef";
        std::string boundary = "----xwebFormBoundary";
        for (int i = 0; i < 16; ++i) boundary += hex[rng() & 15];
        out.content_type = "multipart/form-data; boundary=" + boundary;
        const auto quoted = [](const std::string& s) {
            std::string q;
            for (char c : s) {
                if (c == '"') q += "%22";
                else if (c == '\r') q += "%0D";
                else if (c == '\n') q += "%0A";
                else q += c;
            }
            return q;
        };
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& [n, v] = entries[i];
            out.body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + quoted(n) + "\"";
            if (const auto it = file_at.find(i); it != file_at.end()) {
                const ChosenFile& f = *it->second;
                out.body += "; filename=\"" + quoted(v) + "\"\r\nContent-Type: " + (f.type.empty() ? "application/octet-stream" : f.type) + "\r\n\r\n";
                if (f.bytes) out.body += *f.bytes;
            } else {
                out.body += "\r\n\r\n" + v;
            }
            out.body += "\r\n";
        }
        out.body += "--" + boundary + "--\r\n";
    }
    return out;
}

bool FormState::touched(const Node* control) const {
    const auto it = states_.find(control);
    return it != states_.end() && it->second.touched;
}

namespace {

// Each field that may be kept, in the page's order, shadow trees too, with what it's known by:
// its kind, type, name and id, and which of those alike it is. (How many are alike is in it too:
// with one more or one less, which is which isn't known.)
struct KeptField {
    const Node* node;
    std::string known;
};
bool isSecret(const Node* n) {
    if (n->was_password) return true;
    const auto off = [](const Node* e) { return lower(attrOr(e, "autocomplete")).find("off") != std::string::npos; };
    if (off(n)) return true;
    if (const Node* form = formOwner(n); form && off(form)) return true;
    const std::string how = lower(attrOr(n, "autocomplete"));
    for (const char* secret : {"password", "one-time-code", "cc-"})
        if (how.find(secret) != std::string::npos) return true;
    // (Pages that don't say so: by the names such fields have.)
    for (const char* attr : {"name", "id"}) {
        const std::string name = lower(attrOr(n, attr));
        for (const char* secret : {"passw", "passcode", "pwd", "cvc", "cvv", "cardn", "card-n", "card_n", "ssn", "otp"})
            if (name.find(secret) != std::string::npos) return true;
    }
    return false;
}
std::vector<KeptField> keptFields(const Node* root) {
    std::vector<KeptField> out;
    std::vector<const Node*> todo;
    if (root) todo.push_back(root);
    while (!todo.empty() && out.size() < kMaxFormEntries) {
        const Node* n = todo.back();
        todo.pop_back();
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        if (n->shadow_root) todo.push_back(n->shadow_root);
        switch (controlKind(n)) {
            case ControlKind::Text: case ControlKind::TextArea: case ControlKind::Checkbox: case ControlKind::Radio:
            case ControlKind::Select: case ControlKind::Range: case ControlKind::Color: break;
            default: continue;
        }
        const std::string name = attrOr(n, "name"), id = attrOr(n, "id");
        if (name.size() + id.size() > 512) continue;
        std::string known = n->name + '\n' + lower(attrOr(n, "type")) + '\n' + name + '\n' + id;
        // (Of a group's buttons, each by its value.)
        if (const ControlKind k = controlKind(n); k == ControlKind::Radio || k == ControlKind::Checkbox) known += '\n' + attrOr(n, "value").substr(0, 512);
        out.push_back({n, std::move(known)});
    }
    std::unordered_map<std::string, size_t> all, so_far;
    for (const KeptField& f : out) ++all[f.known];
    for (KeptField& f : out) {
        const size_t count = all[f.known], nth = so_far[f.known]++;
        f.known += '\n' + std::to_string(nth) + '/' + std::to_string(count);
    }
    return out;
}

// What a field has in it, as text; a list's: which of its options, and their values.
std::string inField(const Node* n, const FormState& forms) {
    switch (controlKind(n)) {
        case ControlKind::Checkbox:
        case ControlKind::Radio: return forms.checked(n) ? "1" : "0";
        case ControlKind::Select: {
            std::string out;
            const std::vector<const Node*> options = optionsOf(n);
            const bool several = n->attr("multiple") != nullptr;
            const int one = several ? -1 : forms.selected(n);
            for (size_t i = 0; i < options.size(); ++i)
                if (several ? forms.chosen(n, options[i]) : static_cast<int>(i) == one) out += std::to_string(i) + ' ' + optionValue(options[i]) + '\n';
            return out;
        }
        default: return forms.value(n);
    }
}

std::string printOf(std::string_view s) {
    uint64_t h = 14695981039346656037u;
    for (const char c : s) h = (h ^ static_cast<uint8_t>(c)) * 1099511628211u;
    return std::to_string(h);
}

constexpr std::string_view kSnapshotHead = "fbx-form 1\n";
void addPart(std::string& out, std::string_view part) { out += std::to_string(part.size()) + ':' + std::string(part); }
std::optional<std::string_view> takePart(std::string_view& from) {
    size_t n = 0, i = 0;
    while (i < from.size() && i < 8 && from[i] >= '0' && from[i] <= '9') n = n * 10 + static_cast<size_t>(from[i++] - '0');
    if (i == 0 || i >= from.size() || from[i] != ':' || n > from.size() - i - 1) return std::nullopt;
    const std::string_view part = from.substr(i + 1, n);
    from.remove_prefix(i + 1 + n);
    return part;
}

}  // namespace

std::string formSnapshot(const Node* root, const FormState& forms) {
    std::string out;
    const FormState page;   // (what the page itself says)
    for (const KeptField& f : keptFields(root)) {
        if ((forms.scripted && !forms.touched(f.node)) || isSecret(f.node)) continue;
        const std::string now = inField(f.node, forms), was = inField(f.node, page);
        if (now == was || now.size() > kMaxSnapshotField) continue;
        // (A radio button turned off is another of its group turned on.)
        if (controlKind(f.node) == ControlKind::Radio && now == "0") continue;
        std::string field;
        addPart(field, f.known);
        addPart(field, printOf(was));
        addPart(field, now);
        if (kSnapshotHead.size() + out.size() + field.size() > kMaxSnapshotBytes) continue;
        out += field;
    }
    return out.empty() ? out : std::string(kSnapshotHead) + out;
}

void restoreFormSnapshot(const Node* root, FormState& forms, std::string_view snapshot) {
    if (!root || snapshot.size() > kMaxSnapshotBytes || !snapshot.starts_with(kSnapshotHead)) return;
    snapshot.remove_prefix(kSnapshotHead.size());
    struct Kept { std::string_view was, now; };
    std::unordered_map<std::string_view, Kept> kept;
    while (!snapshot.empty()) {
        const auto known = takePart(snapshot), was = known ? takePart(snapshot) : std::nullopt, now = was ? takePart(snapshot) : std::nullopt;
        if (!now) return;   // (not whole: none of it)
        kept.emplace(*known, Kept{*was, *now});
    }
    const FormState page;
    for (const KeptField& f : keptFields(root)) {
        const auto it = kept.find(f.known);
        if (it == kept.end() || forms.touched(f.node) || isSecret(f.node)) continue;
        // Only into the field as it was: the page's own words the same, and still in it.
        const std::string was = inField(f.node, page), now(it->second.now);
        if (printOf(was) != it->second.was || inField(f.node, forms) != was) continue;
        switch (controlKind(f.node)) {
            case ControlKind::Checkbox: forms.setChecked(f.node, now == "1"); break;
            case ControlKind::Radio:
                if (const Node* other = forms.chosenOf(f.node); now != "1" || (other && forms.touched(other))) continue;
                forms.setChecked(f.node, true);
                break;
            case ControlKind::Select: {
                // Its options where they were, with the values they had.
                std::unordered_set<size_t> chosen;
                const std::vector<const Node*> options = optionsOf(f.node);
                std::string same;
                for (size_t i = 0, at = 0; i < options.size(); ++i) {
                    const std::string line = std::to_string(i) + ' ' + optionValue(options[i]) + '\n';
                    if (now.compare(at, line.size(), line) != 0) continue;
                    chosen.insert(i);
                    at += line.size();
                    same += line;
                }
                if (same != now) continue;
                if (f.node->attr("multiple")) {
                    for (size_t i = 0; i < options.size(); ++i)
                        if (forms.chosen(f.node, options[i]) != chosen.contains(i)) forms.choose(f.node, options[i], chosen.contains(i));
                } else {
                    forms.select(f.node, chosen.empty() ? -1 : static_cast<int>(*chosen.begin()));
                }
                break;
            }
            default: forms.setValue(f.node, fieldValue(f.node, now)); break;
        }
        forms.touch(f.node);
    }
}

}  // namespace fbx::xweb
