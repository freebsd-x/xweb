// What Tab comes to on a page, and in what order, against the HTML standard.

#include <gtest/gtest.h>

#include <string>

#include "xweb/focus.h"
#include "xweb/html_parser.h"

using namespace fbx::xweb;

namespace {

const Node* byId(const Document& doc, const std::string& id) {
    std::vector<const Node*> todo{doc.root()};
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (n->isElement())
            if (const std::string* v = n->attr("id"); v && *v == id) return n;
        todo.insert(todo.end(), n->children.begin(), n->children.end());
    }
    return nullptr;
}

bool all(const Node*) { return true; }

std::string ids(const std::vector<const Node*>& stops) {
    std::string out;
    for (const Node* n : stops) out += (out.empty() ? "" : " ") + (n->attr("id") ? *n->attr("id") : std::string("?"));
    return out;
}

std::string stopsOf(const std::string& html) {
    const auto doc = parseHtml(html);
    return ids(tabStops(doc->root(), FormState{}, all));
}

}  // namespace

TEST(Focus, LinksButtonsAndFieldsAsThePageHasThem) {
    EXPECT_EQ(stopsOf("<a id=a href=/x>x</a><p>text</p><button id=b>b</button><input id=c><select id=d></select><textarea id=e></textarea>"
                      "<input type=checkbox id=f><iframe id=g></iframe><details><summary id=h>s</summary><summary id=no>n</summary></details>"),
              "a b c d e f g h");
}

TEST(Focus, NotWhatTakesNoKeyboard) {
    EXPECT_EQ(stopsOf("<a id=a>no address</a><button id=b disabled>b</button><input type=hidden id=c><fieldset disabled><input id=d></fieldset>"
                      "<a id=e href=/x tabindex=-1>x</a><div id=f>div</div><summary id=g>alone</summary><button id=ok>ok</button>"),
              "ok");
}

TEST(Focus, WhatScrollsIsOneUnlessAStopInItTakesTheKeysThere) {
    const auto of = [](const std::string& html) {
        const auto doc = parseHtml(html);
        return ids(tabStops(doc->root(), FormState{}, all, [](const Node* n) { return n->attr("scrolls") != nullptr; }));
    };
    EXPECT_EQ(of("<button id=a>a</button><div id=b scrolls><p id=p>text</p></div><div id=c scrolls><a id=d href=/x>x</a></div>"), "a b d");
    EXPECT_EQ(of("<div id=out scrolls><div id=in scrolls>text</div></div><div id=no scrolls tabindex=-1>text</div><div id=yes scrolls tabindex=0><a id=e href=/x>x</a></div>"),
              "in yes e");
    EXPECT_EQ(stopsOf("<div id=b scrolls>text</div>"), "");
}

TEST(Focus, AScriptCanGiveItToMore) {
    const auto doc = parseHtml("<div id=a tabindex=-1>item</div><div id=b>div</div><button id=c disabled tabindex=0>c</button><a id=d href=/x>x</a>");
    EXPECT_TRUE(isFocusable(byId(*doc, "a")));
    EXPECT_FALSE(isTabStop(byId(*doc, "a")));
    EXPECT_FALSE(isFocusable(byId(*doc, "b")));
    EXPECT_FALSE(isFocusable(byId(*doc, "c")));
    EXPECT_TRUE(isFocusable(byId(*doc, "d")));
    EXPECT_FALSE(isFocusable(nullptr));
}

TEST(Focus, TabIndex) {
    EXPECT_EQ(stopsOf("<a id=a href=/x>x</a><div id=b tabindex=0>b</div><button id=c tabindex=2>c</button><button id=d tabindex=1>d</button>"
                      "<button id=e tabindex=1>e</button><button id=f tabindex=nonsense>f</button>"),
              "d e c a b f");
}

TEST(Focus, InertAndHidden) {
    const auto doc = parseHtml("<div inert><button id=a>a</button></div><button id=b>b</button><button id=c>c</button>");
    const Node* hidden = byId(*doc, "b");
    EXPECT_EQ(ids(tabStops(doc->root(), FormState{}, [&](const Node* n) { return n != hidden; })), "c");
}

TEST(Focus, AGroupOfRadioButtonsIsOneStop) {
    const char* html = "<form><input type=radio name=r id=a><input type=radio name=r id=b><input type=radio name=r id=c></form>"
                       "<input type=radio name=r id=other><input type=radio id=x><input type=radio id=y>";
    EXPECT_EQ(stopsOf(html), "a other x y");
    const auto doc = parseHtml(html);
    FormState forms;
    forms.activate(byId(*doc, "b"));
    EXPECT_EQ(ids(tabStops(doc->root(), forms, all)), "b other x y");
    const Node* a = byId(*doc, "a");
    const Node* c = byId(*doc, "c");
    EXPECT_EQ(nextRadio(doc->root(), a, false, all), c);
    EXPECT_EQ(nextRadio(doc->root(), c, true, all), a);
    EXPECT_EQ(nextRadio(doc->root(), byId(*doc, "x"), true, all), nullptr);
}

TEST(Focus, NextAndPast) {
    const auto doc = parseHtml("<button id=a>a</button><p id=p>text</p><button id=b>b</button><p id=q>text</p>");
    const Node* root = doc->root();
    const auto stops = tabStops(root, FormState{}, all);
    const Node* a = byId(*doc, "a");
    const Node* b = byId(*doc, "b");
    EXPECT_EQ(nextTabStop(stops, root, nullptr, true), a);
    EXPECT_EQ(nextTabStop(stops, root, nullptr, false), b);
    EXPECT_EQ(nextTabStop(stops, root, a, true), b);
    EXPECT_EQ(nextTabStop(stops, root, b, true), nullptr);
    EXPECT_EQ(nextTabStop(stops, root, a, false), nullptr);
    // From what was pressed, which is no stop itself.
    EXPECT_EQ(nextTabStop(stops, root, byId(*doc, "p"), true), b);
    EXPECT_EQ(nextTabStop(stops, root, byId(*doc, "p"), false), a);
    EXPECT_EQ(nextTabStop(stops, root, byId(*doc, "q"), true), nullptr);
    EXPECT_EQ(nextTabStop({}, root, a, true), nullptr);
}

// What can be written in: the box itself is a stop, what's in it isn't one for that; contenteditable
// is said by the nearest that says true or false.
TEST(Focus, AnEditableBoxIsAStop) {
    EXPECT_EQ(stopsOf("<div id=a contenteditable>x <b id=b>y</b><p id=c contenteditable=true>z</p></div><div id=d contenteditable=false>x</div>"
                      "<div id=e contenteditable=PlainText-Only>x</div><div id=f contenteditable tabindex=-1>x</div><div id=g contenteditable=what>x</div>"),
              "a e");
    const auto doc = parseHtml("<div id=a contenteditable><p id=b>x</p><p id=c contenteditable=inherit>x</p><p id=d contenteditable=false>x<i id=e contenteditable>y</i></p></div><p id=f>x</p>");
    const auto host = [&](const char* id) { const Node* h = editingHost(byId(*doc, id)); return h ? *h->attr("id") : std::string("none"); };
    EXPECT_EQ(host("a") + host("b") + host("c") + host("d") + host("e") + host("f"), "aaanoneenone");
    EXPECT_EQ(editingHost(byId(*doc, "b")->children[0]), byId(*doc, "a"));
    EXPECT_TRUE(isFocusable(byId(*doc, "a")));
    EXPECT_FALSE(isFocusable(byId(*doc, "b")));
    EXPECT_EQ(editingHost(nullptr), nullptr);
}
