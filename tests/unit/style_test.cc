#include <gtest/gtest.h>
#include <functional>

#include <string>
#include <unordered_map>
#include <vector>

#include "xweb/html_parser.h"
#include "xweb/forms.h"
#include "xweb/style.h"
#include "xweb/query.h"

using namespace fbx::xweb;

namespace {

struct Styled {
    std::unique_ptr<Document> doc;
    std::unique_ptr<StyledDocument> styles;

    const Node* byId(const std::string& id) const {
        std::vector<const Node*> todo{doc->root()};
        while (!todo.empty()) {
            const Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) return n;
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
        return nullptr;
    }
    const ComputedStyle& of(const std::string& id) const {
        const ComputedStyle* s = styles->styleOf(byId(id));
        EXPECT_NE(s, nullptr) << id;
        static const ComputedStyle none;
        return s ? *s : none;
    }
};

Styled style(const std::string& html, const StyledDocument::SheetLoader& loader = {}) {
    Styled s;
    s.doc = parseHtml("<!doctype html>" + html);
    s.styles = std::make_unique<StyledDocument>(*s.doc, css::MediaContext{800, 600}, loader);
    return s;
}

constexpr Color kRed{255, 0, 0, 255}, kBlue{0, 0, 255, 255};

}  // namespace

// cursor: inherited, but not by links and controls (theirs is by what they are); a picture's
// fallback; what isn't a shape changes nothing.
TEST(ScrollSnap, WhereARowStopsAndHowFar) {
    const auto s = style("<div id=a style='scroll-snap-type:x mandatory;scroll-padding:1px 2px 3px 4px;scroll-behavior:smooth'><p id=b style='scroll-snap-align:center'></p>"
                         "<p id=c style='scroll-snap-align:start end;scroll-margin-inline:5px 6px;scroll-margin-top:-7px'></p></div><p id=d style='scroll-snap-type:both'></p>");
    using Snap = ComputedStyle::Snap;
    using To = ComputedStyle::SnapTo;
    const ComputedStyle &a = s.of("a"), &b = s.of("b"), &c = s.of("c"), &d = s.of("d");
    EXPECT_TRUE(a.snap_type[0] == Snap::Always && a.snap_type[1] == Snap::None && a.scroll_smooth);
    EXPECT_FLOAT_EQ(a.scroll_padding[0], 1);
    EXPECT_FLOAT_EQ(a.scroll_padding[3], 4);
    EXPECT_TRUE(b.snap_align[0] == To::Center && b.snap_align[1] == To::Center && b.snap_type[0] == Snap::None && !b.scroll_smooth);   // (none of it inherited)
    EXPECT_TRUE(c.snap_align[0] == To::End && c.snap_align[1] == To::Start);   // (down, then across)
    EXPECT_FLOAT_EQ(c.scroll_margin[3], 5);
    EXPECT_FLOAT_EQ(c.scroll_margin[1], 6);
    EXPECT_FLOAT_EQ(c.scroll_margin[0], -7);
    EXPECT_TRUE(d.snap_type[0] == Snap::Near && d.snap_type[1] == Snap::Near);
}

// Which way a box hides what it's no room for: one way leaves the other as it was.
TEST(Cascade, OverflowHiddenEachWay) {
    const auto s = style("<p id=a style='overflow-x:hidden'></p><p id=b style='overflow:hidden auto'></p><p id=c style='overflow:clip;overflow-y:visible'></p>"
                         "<p id=d style='overflow-y:scroll'></p>");
    const auto of = [&](const char* id) { return std::pair{s.of(id).hides_x, s.of(id).hides_y}; };
    EXPECT_EQ(of("a"), (std::pair{true, false}));
    EXPECT_EQ(of("b"), (std::pair{true, false}));
    EXPECT_EQ(of("c"), (std::pair{true, false}));
    EXPECT_EQ(of("d"), (std::pair{false, false}));
}

TEST(Cascade, Cursor) {
    const auto s = style("<div id=a style='cursor:grab'><b id=b>x</b><a id=l href=x>l</a><input id=i><a id=m href=x style='cursor:wait'><i id=n>x</i></a></div>"
                         "<p id=c style='cursor:url(x.png) 4 12, url(y.png), crosshair'></p><p id=d style='cursor:none;cursor:bogus'></p>"
                         "<p id=e style='cursor:-webkit-grabbing'></p>");
    const auto of = [&](const char* id) { return std::string(kCursorNames[s.of(id).cursor]); };
    EXPECT_EQ(of("a") + " " + of("b") + " " + of("l") + " " + of("i") + " " + of("m") + " " + of("n"), "grab grab auto auto wait wait");
    EXPECT_EQ(of("c") + " " + of("d") + " " + of("e"), "crosshair none grabbing");
}

// What's on the full screen covers it whatever it's in: nothing of what holds it moves,
// fades or clips it, and the page's own rules don't count.
TEST(Cascade, FullScreenElement) {
    const auto page = [](bool on) {
        Styled s;
        s.doc = parseHtml("<!doctype html><style>#in{transform:scale(.5);opacity:.5;z-index:3 !important;position:relative}"
                          "#box{width:10px;margin:5px !important;position:static}</style><div id=in><div id=box></div></div>");
        if (on) {
            const_cast<Node*>(s.byId("box"))->full_screen = 1;
            for (Node* n = s.byId("box")->parent; n && n->isElement(); n = n->parent) n->full_screen = 2;
        }
        s.styles = std::make_unique<StyledDocument>(*s.doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{});
        return s;
    };
    EXPECT_EQ(page(false).of("box").position, Position::Static);
    const auto s = page(true);
    EXPECT_EQ(s.of("box").position, Position::Fixed);
    EXPECT_EQ(s.of("box").z_index, 2147483647);   // (over ::backdrop)
    EXPECT_EQ(s.of("box").margin[0].px, 0);
    EXPECT_EQ(s.of("in").opacity, 1);
    EXPECT_EQ(s.of("in").z_index, 2147483647);
    EXPECT_FALSE(s.of("in").linearlyTransformed());
}

TEST(Cascade, SpecificityThenOrder) {
    const auto s = style("<style>#a{color:red} .b{color:blue} div{color:green} .c{color:red} .c{color:blue}</style>"
                         "<div id=a class=b></div><div id=d class=b></div><div id=e class=c></div>");
    EXPECT_EQ(s.of("a").color, kRed);
    EXPECT_EQ(s.of("d").color, kBlue);
    EXPECT_EQ(s.of("e").color, kBlue);
}

// A sheet whose text changes is read again, and one whose text is the same isn't, for a
// <style> (kept by the element and its text), and for a linked sheet (by its address).
TEST(Cascade, ChangedSheetTextIsReadAgain) {
    std::string linked = "#b { color: red }";
    const StyledDocument::SheetLoader loader = [&](const std::string&) { return linked; };
    auto s = style("<link rel=stylesheet href=x.css><style id=sheet>#a { color: red }</style><div id=a></div><div id=b></div>", loader);
    EXPECT_EQ(s.of("a").color, kRed);
    EXPECT_EQ(s.of("b").color, kRed);
    const Node* sheet = s.byId("sheet");
    ASSERT_TRUE(sheet && sheet->children.size() == 1);
    Node* text = sheet->children[0];
    ASSERT_EQ(text->type, NodeType::Text);
    ASSERT_EQ(text->data, "#a { color: red }");
    text->data = "#a { color: blue }";
    linked = "#b { color: blue }";
    s.styles = std::make_unique<StyledDocument>(*s.doc, css::MediaContext{800, 600}, loader);
    EXPECT_EQ(s.of("a").color, kBlue);
    EXPECT_EQ(s.of("b").color, kBlue);
    // And back (the same element, its text as it first was).
    text->data = "#a { color: red }";
    s.styles = std::make_unique<StyledDocument>(*s.doc, css::MediaContext{800, 600}, loader);
    EXPECT_EQ(s.of("a").color, kRed);
}

// Cascade layers: what's in no layer beats any layer whatever its specificity, later
// layers (in the order first named) beat earlier ones; !important the other way round.
// hmall.com's reset in @layer base (html.x a{font-size:14px}) beat its own .tab rules.
TEST(Cascade, ColorMixWeightsMayBeCalcs) {
    // JetBrains' theme colours (kotlinlang.org's buttons): weights as calc() of percentages.
    const auto s = style("<style>:root{--l:1;--d:0}</style><div id=a style='background:color-mix(in srgb,#6B57FF calc(100% * var(--l, 1)),#8473FF calc(100% * var(--d, 0)))'></div>"
                         "<div id=b style='background:color-mix(in srgb,calc(50%) #6B57FF,#8473FF)'></div>");
    EXPECT_EQ(s.of("a").background.r, 107);
    EXPECT_EQ(s.of("a").background.a, 255);
    EXPECT_EQ(s.of("b").background.g, 101);
}

TEST(Cascade, UnderlinesStopAtInlineBlocks) {
    const auto s = style("<style>a{text-decoration:underline}</style><a><b id=b>x</b><button id=c>x</button>"
                         "<i id=i style='display:inline-block'>x</i><i id=f style='float:left'>x</i><i id=p style='position:absolute'>x</i></a>");
    EXPECT_TRUE(s.of("b").underline);
    EXPECT_FALSE(s.of("c").underline);
    EXPECT_FALSE(s.of("i").underline);
    EXPECT_FALSE(s.of("f").underline);
    EXPECT_FALSE(s.of("p").underline);
}

TEST(Cascade, ZIndexTakesACalcOfNumbers) {
    // nodejs.org's glow: `z-index: calc(-10)`, behind the page, not over its code tabs.
    const auto s = style("<div id=a style='position:absolute;z-index:calc(-10)'></div><div id=b style='position:absolute;z-index:calc(2 * 3 - 4.6)'></div>");
    EXPECT_TRUE(s.of("a").z_set);
    EXPECT_EQ(s.of("a").z_index, -10);
    EXPECT_EQ(s.of("b").z_index, 1);
}

TEST(Cascade, Layers) {
    const auto s = style("<style>@layer base, theme; @layer theme{#b{color:lime}} @layer base{html div#a{color:red} #b{color:red} #c{color:red!important}}"
                         ".a{color:blue} .c{color:blue!important}</style>"
                         "<div id=a class=a></div><div id=b></div><div id=c class=c></div>");
    EXPECT_EQ(s.of("a").color, kBlue);    // unlayered over a layered one more specific
    EXPECT_EQ(s.of("b").color, (Color{0, 255, 0, 255}));   // theme, named second, over base
    EXPECT_EQ(s.of("c").color, kRed);     // a layer's !important over an unlayered one's
}

TEST(Cascade, ExpensiveSelectorFailsAlone) {
    // cnn.com: a :has() over a whole page's section ran out of matching steps, and every rule
    // after it went unmatched for that element (`*` with box-sizing: inherit among them).
    std::string many;
    for (int i = 0; i < 30000; ++i) many += "<i></i>";
    const auto s = style("<style>html{box-sizing:border-box} *{box-sizing:inherit} .w:not(:has(.none)){padding-top:3px}</style>"
                         "<section id=w class=w>" + many + "</section>");
    EXPECT_TRUE(s.of("w").border_box);
}

TEST(Cascade, GapInherit) {
    // techcrunch.com's WordPress menu: the list's gap is inherit, its nav's gap from :root :where(...).
    const auto s = style("<style>:root{--g:24px}:root :where(.n){gap:var(--g)}.n ul{gap:inherit}</style><nav class=n id=n><ul id=u></ul></nav>");
    EXPECT_FLOAT_EQ(s.of("n").column_gap, 24);
    EXPECT_FLOAT_EQ(s.of("u").column_gap, 24);
    EXPECT_FLOAT_EQ(s.of("u").row_gap, 24);
}

TEST(Cascade, LogicalBorderAxes) {
    // Tailwind v4's border-y-4 / border-x-2: border-block-width, border-inline-*.
    const auto s = style("<style>#a{border-style:solid;border-block-width:4px;border-inline-width:2px 6px;border-block-color:red}"
                         "#b{border-block:3px solid blue}</style><p id=a></p><p id=b></p>");
    EXPECT_FLOAT_EQ(s.of("a").border_width[0], 4);
    EXPECT_FLOAT_EQ(s.of("a").border_width[2], 4);
    EXPECT_FLOAT_EQ(s.of("a").border_width[3], 2);   // inline-start: left
    EXPECT_FLOAT_EQ(s.of("a").border_width[1], 6);
    EXPECT_EQ(s.of("a").border_color[0].r, 255);
    EXPECT_FLOAT_EQ(s.of("b").border_width[0], 3);
    EXPECT_FLOAT_EQ(s.of("b").border_width[2], 3);
    EXPECT_FLOAT_EQ(s.of("b").border_width[1], 0);
}

TEST(Cascade, FlexPropertiesUnsetAndInherit) {
    // nationalgeographic.com: order: 2, then order: unset at wide widths, is 0 again.
    const auto s = style("<style>#a{order:2;flex-grow:3;align-self:center}#a{order:unset;flex-grow:initial}"
                         "#p{justify-content:center;flex-direction:column}#c{justify-content:inherit;flex-direction:inherit}</style>"
                         "<div id=a></div><div id=p><div id=c></div></div>");
    EXPECT_EQ(s.of("a").order, 0);
    EXPECT_FLOAT_EQ(s.of("a").flex_grow, 0);
    EXPECT_EQ(s.of("a").align_self, FlexAlign::Center);
    EXPECT_EQ(s.of("c").justify_content, FlexAlign::Center);
    EXPECT_TRUE(s.of("c").flex_column);
}

TEST(Cascade, ImportantInlineAndHints) {
    const auto s = style("<style>#a{color:red!important} #b{color:red} #c{background-color:red}</style>"
                         "<div id=a style='color:blue'></div><div id=b style='color:blue'></div>"
                         "<div id=c bgcolor=blue></div><div id=d bgcolor=blue></div>");
    EXPECT_EQ(s.of("a").color, kRed);
    EXPECT_EQ(s.of("b").color, kBlue);
    EXPECT_EQ(s.of("c").background, kRed);   // a hint loses to any author rule
    EXPECT_EQ(s.of("d").background, kBlue);
}

TEST(Cascade, Inheritance) {
    const auto s = style("<style>#p{color:red;font-size:20px;margin:7px;line-height:1.5} #k{color:blue;margin:inherit} #i{color:initial}</style>"
                         "<div id=p><span id=c></span><span id=k></span><span id=i></span></div>");
    EXPECT_EQ(s.of("c").color, kRed);
    EXPECT_FLOAT_EQ(s.of("c").font_size, 20);
    EXPECT_FLOAT_EQ(s.of("c").margin[Top].px, 0);       // not inherited
    EXPECT_FLOAT_EQ(s.of("k").margin[Top].px, 7);       // unless asked
    EXPECT_FLOAT_EQ(s.of("c").usedLineHeight(), 30);
    EXPECT_EQ(s.of("i").color, (Color{0, 0, 0, 255}));
}

TEST(Colors, Forms) {
    const auto c = [](const std::string& v) {
        Color out{1, 2, 3, 4};
        EXPECT_TRUE(parseColor(css::tokenize(v), Color{9, 9, 9, 255}, out)) << v;
        return out;
    };
    EXPECT_EQ(c("#f00"), kRed);
    EXPECT_EQ(c("#ff0000"), kRed);
    EXPECT_EQ(c("#ff000080"), (Color{255, 0, 0, 128}));
    EXPECT_EQ(c("red"), kRed);
    EXPECT_EQ(c("RED"), kRed);
    EXPECT_EQ(c("rgb(255,0,0)"), kRed);
    EXPECT_EQ(c("rgb(255 0 0)"), kRed);
    EXPECT_EQ(c("rgb(100%, 0%, 0%)"), kRed);
    EXPECT_EQ(c("rgba(255,0,0,.5)"), (Color{255, 0, 0, 128}));
    EXPECT_EQ(c("rgb(255 0 0 / 50%)"), (Color{255, 0, 0, 128}));
    EXPECT_EQ(c("hsl(0,100%,50%)"), kRed);
    EXPECT_EQ(c("hsl(120,100%,25%)"), (Color{0, 128, 0, 255}));
    EXPECT_EQ(c("transparent"), (Color{0, 0, 0, 0}));
    EXPECT_EQ(c("currentcolor"), (Color{9, 9, 9, 255}));
    Color out;
    EXPECT_FALSE(parseColor(css::tokenize("#12"), {}, out));
    EXPECT_FALSE(parseColor(css::tokenize("notacolor"), {}, out));
    EXPECT_FALSE(parseColor(css::tokenize("red blue"), {}, out));
}

TEST(Values, MathsFunctions) {
    const auto px = [](const std::string& v) {
        const auto s = style(("<style>#a{margin-left:7777px;margin-left:" + v + "}</style><div id=a></div>").c_str());   // (a width is never below 0)
        return s.of("a").margin[Left].px;
    };
    EXPECT_FLOAT_EQ(20, px("calc(max(1, 2) * 10px)"));       // (was dropped)
    EXPECT_FLOAT_EQ(100, px("round(101px, 10px)"));
    EXPECT_FLOAT_EQ(110, px("round(up, 101px, 10px)"));
    EXPECT_FLOAT_EQ(-100, px("calc(1px * round(to-zero, -109, 10))"));
    EXPECT_FLOAT_EQ(5, px("mod(-13px, 6px)"));
    EXPECT_FLOAT_EQ(-1, px("rem(-13px, 6px)"));
    EXPECT_FLOAT_EQ(50, px("calc(sin(30deg) * 100px)"));
    EXPECT_NEAR(50, px("calc(cos(calc(1rad * pi / 3)) * 100px)"), 1e-3);
    EXPECT_FLOAT_EQ(5, px("hypot(3px, 4px)"));
    EXPECT_FLOAT_EQ(80, px("calc(pow(2, 3) * 10px)"));
    EXPECT_FLOAT_EQ(30, px("calc(sqrt(9) * 10px)"));
    EXPECT_FLOAT_EQ(30, px("calc(log(8, 2) * exp(0) * 10px)"));
    EXPECT_FLOAT_EQ(13, px("abs(-13px)"));
    EXPECT_FLOAT_EQ(-10, px("calc(sign(-13px) * 10px)"));
    for (const char* wrong : {"round(10px, 5)", "sin(5px)", "mod(5px)", "pow(2px, 2)", "round(sideways, 5px, 1px)", "abs()"}) EXPECT_FLOAT_EQ(7777, px(wrong)) << wrong;
}

TEST(Values, LengthsAndCalc) {
    const auto s = style("<style>html{font-size:10px}#a{font-size:20px;margin:1em 2rem 10% 1vw;width:calc(100% - 2em);height:calc((1px + 2px)*3)}"
                         "#b{width:min(100px,50px);height:max(1px,2px);margin:clamp(1px,5px,3px)}</style><div id=a></div><div id=b></div>");
    const ComputedStyle& a = s.of("a");
    EXPECT_FLOAT_EQ(a.margin[Top].px, 20);
    EXPECT_FLOAT_EQ(a.margin[Right].px, 20);
    EXPECT_FLOAT_EQ(a.margin[Bottom].percent, 10);
    EXPECT_FLOAT_EQ(a.margin[Left].px, 8);
    EXPECT_FLOAT_EQ(a.width.percent, 100);
    EXPECT_FLOAT_EQ(a.width.px, -40);
    EXPECT_FLOAT_EQ(a.width.resolve(800), 760);
    EXPECT_FLOAT_EQ(a.height.px, 9);
    EXPECT_FLOAT_EQ(s.of("b").width.px, 50);
    EXPECT_FLOAT_EQ(s.of("b").height.px, 2);
    EXPECT_FLOAT_EQ(s.of("b").margin[Top].px, 3);
}

TEST(Values, ShorthandsExpand) {
    const auto s = style("<style>#a{margin:1px 2px;padding:1px 2px 3px;border:4px solid red;border-left:none}"
                         "#b{font:italic bold 12px/30px serif}#c{background:blue url(x.png) no-repeat}#d{border-width:1px;border-style:solid}"
                         "#e{border-style:solid;border-width:0}#f{border-width:5px}</style>"
                         "<div id=a></div><div id=b></div><div id=c></div><div id=d></div><div id=e></div><div id=f></div>");
    const ComputedStyle& a = s.of("a");
    EXPECT_FLOAT_EQ(a.margin[Left].px, 2);
    EXPECT_FLOAT_EQ(a.padding[Bottom].px, 3);
    EXPECT_FLOAT_EQ(a.padding[Left].px, 2);
    EXPECT_FLOAT_EQ(a.border_width[Top], 4);
    EXPECT_FLOAT_EQ(a.border_width[Left], 0);
    EXPECT_EQ(a.border_color[Top], kRed);
    const ComputedStyle& b = s.of("b");
    EXPECT_TRUE(b.italic);
    EXPECT_EQ(b.font_weight, 700);
    EXPECT_FLOAT_EQ(b.font_size, 12);
    EXPECT_FLOAT_EQ(b.usedLineHeight(), 30);
    EXPECT_EQ(b.font_family, "serif");
    EXPECT_EQ(s.of("c").background, kBlue);
    EXPECT_FLOAT_EQ(s.of("d").border_width[Top], 1);
    EXPECT_FLOAT_EQ(s.of("e").border_width[Top], 0);
    EXPECT_FLOAT_EQ(s.of("f").border_width[Top], 0);   // a width alone, with no style, draws nothing
}

TEST(Values, InvalidDeclarationsAreIgnored) {
    const auto s = style("<style>#a{color:red;color:nonsense;width:10px;width:ten;margin:1px 2px 3px 4px 5px}</style><div id=a></div>");
    EXPECT_EQ(s.of("a").color, kRed);
    EXPECT_FLOAT_EQ(s.of("a").width.px, 10);
    EXPECT_FLOAT_EQ(s.of("a").margin[Top].px, 0);
}

TEST(Css, PropertyNumbers) {
    const auto decls = css::parseDeclarations("Margin-Inline-Start: 1px; margin-inline-start: 2px; --Tw: 3; color: red");
    ASSERT_EQ(decls.size(), 4u);
    EXPECT_NE(decls[0].id, 0);
    EXPECT_EQ(decls[0].id, decls[1].id);   // the same name, any case
    EXPECT_EQ(decls[2].id, 0);             // custom: none
    EXPECT_NE(decls[3].id, decls[0].id);
    EXPECT_EQ(css::propertyId("color"), decls[3].id);
}

TEST(CustomProperties, ResolveAndInherit) {
    const auto s = style("<style>:root{--c:#f00;--w:10px;--d:var(--w)}#a{color:var(--c);width:var(--d);height:var(--none,5px);margin:var(--none)}"
                         "#b{--c:blue;color:var(--c)}</style><div id=a><i id=k></i></div><div id=b></div>");
    EXPECT_EQ(s.of("a").color, kRed);
    EXPECT_FLOAT_EQ(s.of("a").width.px, 10);
    EXPECT_FLOAT_EQ(s.of("a").height.px, 5);
    EXPECT_EQ(s.of("k").color, kRed);
    EXPECT_EQ(s.of("b").color, kBlue);
}

TEST(CustomProperties, LayersThroughDeepNestingAndResets) {
    // Each level sets one more over what it has (layered, flattened past a few levels);
    // initial clears a name for the subtree, inherit brings the parent's back.
    std::string html = "<style>:root{--w:1px;--h:2px}";
    for (int i = 0; i < 20; ++i) html += ".l" + std::to_string(i) + "{--v" + std::to_string(i) + ":" + std::to_string(i + 3) + "px}";
    html += ".l12{--w:7px}.l15{--h:initial}#t{width:var(--w);height:var(--h,9px);margin-left:var(--v0);margin-right:var(--v19)}"
            "#u{--w:inherit;width:var(--w)}#s{--q:3px}#s::before{content:'';--w:4px}</style>";
    for (int i = 0; i < 20; ++i) html += "<div class=l" + std::to_string(i) + ">";
    html += "<div id=t><div id=u></div></div>";
    for (int i = 0; i < 20; ++i) html += "</div>";
    html += "<div id=s style='width:var(--w)'></div>";
    const auto s = style(html);
    EXPECT_FLOAT_EQ(s.of("t").width.px, 7);
    EXPECT_FLOAT_EQ(s.of("t").height.px, 9);
    EXPECT_FLOAT_EQ(s.of("t").margin[Left].px, 3);
    EXPECT_FLOAT_EQ(s.of("t").margin[Right].px, 22);
    EXPECT_FLOAT_EQ(s.of("u").width.px, 7);
    EXPECT_FLOAT_EQ(s.of("s").width.px, 1);   // its ::before's --w is its own
}

TEST(CustomProperties, CyclesAndExpansionBombsAreHarmless) {
    std::string css = "<style>:root{--a:var(--b);--b:var(--a);--x0:1px";
    for (int i = 1; i < 40; ++i)
        css += ";--x" + std::to_string(i) + ":var(--x" + std::to_string(i - 1) + ") var(--x" + std::to_string(i - 1) + ")";
    css += "}#a{width:var(--a);height:var(--x39);margin:1px}</style><div id=a></div>";
    const auto s = style(css);
    EXPECT_TRUE(s.of("a").width.is_auto);
    EXPECT_TRUE(s.of("a").height.is_auto);
    EXPECT_FLOAT_EQ(s.of("a").margin[Top].px, 1);
}

TEST(CustomProperties, InvalidVariablesTakeTheFallback) {
    // initial unsets a variable; one referring to a missing variable is invalid itself;
    // an empty one is valid (the space toggle light-dark() polyfills use).
    const auto s = style("<style>:root{--off:initial;--on: ;--t1:var(--off) blue;--t2:var(--on) blue;--t3:var(--nope) 1px}"
                         "#a{color:var(--t1,red);background-color:var(--t2,red);width:var(--t3,7px)}"
                         "#b{--on:inherit;--t2:var(--on) blue;color:var(--t2,red)}</style><div id=a></div><div id=b></div>");
    EXPECT_EQ(s.of("a").color, kRed);
    EXPECT_EQ(s.of("a").background, kBlue);
    EXPECT_FLOAT_EQ(s.of("a").width.px, 7);
    EXPECT_EQ(s.of("b").color, kBlue);
}

// light-dark() picks by the element's colour scheme: its second where that's dark only
// (MDN's hero, color-scheme: dark, its colours light-dark(...) through variables, was light).
TEST(CustomProperties, LightDarkFollowsColorScheme) {
    const auto s = style("<style>:root{color-scheme:light dark;--bg:light-dark(red,blue)}.d{color-scheme:dark}"
                         "#a,#b{background-color:var(--bg);color:light-dark(blue,red)}</style>"
                         "<div id=a></div><div class=d><div id=b></div></div>");
    EXPECT_EQ(s.of("a").background, kRed);
    EXPECT_EQ(s.of("a").color, kBlue);
    EXPECT_EQ(s.of("b").background, kBlue);
    EXPECT_EQ(s.of("b").color, kRed);
}

TEST(CustomProperties, FailedFallbacksDontMultiply) {
    std::string css = "<style>:root{--v0:var(--missing)";
    for (int i = 1; i < 40; ++i)
        css += ";--v" + std::to_string(i) + ":var(--v" + std::to_string(i - 1) + ",var(--v" + std::to_string(i - 1) + "))";
    css += "}#a{width:var(--v39,3px)}</style><div id=a></div>";
    const auto s = style(css);
    EXPECT_FLOAT_EQ(s.of("a").width.px, 3);
}

TEST(Selectors, HostileSelectorsStopEarly) {
    std::string css = "<style>";
    for (int i = 0; i < 40; ++i) css += "div ";
    css += "#no{color:red}</style>";
    std::string body;
    for (int i = 0; i < 400; ++i) body += "<div>";
    body += "<span id=a></span>";
    const auto s = style(css + body);
    EXPECT_NE(s.styles->styleOf(s.byId("a")), nullptr);
}

TEST(Sheets, LinksImportsAndMedia) {
    const auto loader = [](const std::string& href) -> std::string {
        if (href == "a.css") return "@import 'b.css'; #a{color:red}";
        if (href == "b.css") return "#b{color:blue} @import 'late.css';";
        if (href == "loop.css") return "@import 'loop.css'; #c{color:red}";
        return {};
    };
    const auto s = style("<link rel=stylesheet href=a.css><link rel=stylesheet href=loop.css><link rel=stylesheet media=print href=a.css>"
                         "<link rel='alternate stylesheet' href=b.css><style media=print>#d{color:red}</style>"
                         "<div id=a></div><div id=b></div><div id=c></div><div id=d></div>", loader);
    EXPECT_EQ(s.of("a").color, kRed);
    EXPECT_EQ(s.of("b").color, kBlue);
    EXPECT_EQ(s.of("c").color, kRed);
    EXPECT_EQ(s.of("d").color, (Color{0, 0, 0, 255}));
}

TEST(Sheets, AStylePreloadIsAskedForButNotApplied) {
    // Fetched for its "load" (a script's preload: React's), its rules not the page's yet.
    std::vector<std::string> asked;
    const auto loader = [&asked](const std::string& href) -> std::string {
        asked.push_back(href);
        return "#a{color:red}";
    };
    const auto s = style("<link rel=preload as=style href=p.css><link rel=preload as=font href=f.woff2><div id=a></div>", loader);
    EXPECT_EQ(asked, std::vector<std::string>{"p.css"});
    EXPECT_EQ(s.of("a").color, (Color{0, 0, 0, 255}));
}

TEST(Display, UaSheetAndNone) {
    const auto s = style("<div id=d><span id=sp></span><li id=li></li><p id=hid hidden></p></div><div style=display:none><b id=under></b></div>");
    EXPECT_EQ(s.of("d").display, Display::Block);
    EXPECT_EQ(s.of("sp").display, Display::Inline);
    EXPECT_EQ(s.of("li").display, Display::ListItem);
    EXPECT_EQ(s.of("hid").display, Display::None);
    EXPECT_EQ(s.styles->styleOf(s.byId("under")), nullptr);
}

TEST(FontSize, MonospaceKeywordsAreSmaller) {
    const auto s = style("<style>#m{font-family:monospace}#n{font-family:monospace;font-size:large}#x{font-family:monospace;font-size:20px}"
                         "#o{font-size:large}</style><div id=m></div><div id=n></div><div id=x></div><div id=o></div><pre id=p></pre>");
    EXPECT_FLOAT_EQ(s.of("m").font_size, 13);
    EXPECT_FLOAT_EQ(s.of("n").font_size, 13 * 18.0f / 16);
    EXPECT_FLOAT_EQ(s.of("x").font_size, 20);
    EXPECT_FLOAT_EQ(s.of("o").font_size, 18);
    EXPECT_FLOAT_EQ(s.of("p").font_size, 13);
}

TEST(Sheets, ImportsAreRelativeToTheirSheet) {
    const auto loader = [](const std::string& href) -> std::string {
        if (href == "css/a.css") return "@import 'b.css';";
        if (href == "css/b.css") return "#a{color:red}";
        return {};
    };
    EXPECT_EQ(style("<link rel=stylesheet href=css/a.css><div id=a></div>", loader).of("a").color, kRed);
}

TEST(Hints, OldPresentationalAttributes) {
    const auto s = style("<img id=i align=right hspace=3><table id=t cellspacing=7 cellpadding=5><tr><td id=c valign=top nowrap>x</td></tr></table>");
    EXPECT_EQ(s.of("i").float_side, Float::Right);
    EXPECT_FLOAT_EQ(s.of("i").margin[Left].px, 3);
    EXPECT_FLOAT_EQ(s.of("t").border_spacing, 7);
    EXPECT_FLOAT_EQ(s.of("c").padding[Top].px, 5);
    EXPECT_EQ(s.of("c").vertical_align, VerticalAlign::Top);
    EXPECT_EQ(s.of("c").white_space, WhiteSpace::NoWrap);
}

TEST(FontFamily, KeepsTheWholeList) {
    const auto s = style("<div id=a style='font-family:\"No Such\", Other Name ,serif'></div><div id=b></div>");
    EXPECT_EQ(s.of("a").font_family, "No Such,Other Name,serif");
    EXPECT_EQ(s.of("b").font_family, "sans-serif");
}

TEST(Pseudo, GetTheirOwnStyle) {
    const auto s = style("<style>#a::before{content:'x';color:red;display:block}#b::after{color:red}</style><div id=a></div><div id=b></div>");
    const ComputedStyle* before = s.styles->beforeOf(s.byId("a"));
    ASSERT_NE(before, nullptr);
    EXPECT_EQ(before->color, kRed);
    EXPECT_EQ(before->display, Display::Block);
    EXPECT_EQ(before->content, "x");
    EXPECT_EQ(s.styles->afterOf(s.byId("b")), nullptr);   // no content, no box
}

namespace {
std::vector<WebFontFace> facesOf(const std::string& css, float width = 800) {
    const auto doc = parseHtml("<!doctype html><style>" + css + "</style><p>x");
    const StyledDocument styles(*doc, {width, 600});
    return styles.fontFaces();
}
}  // namespace

TEST(FontFace, ReadsItsDescriptors) {
    const auto f = facesOf("@font-face{font-family:\"My Font\";font-weight:100 900;font-style:italic;"
                           "src:local(x),url(a.eot) format('embedded-opentype'),url(b.svg),url(c.woff2?v=1) format('woff2'),url('d.ttf')}");
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].family, "my font");
    EXPECT_EQ(f[0].weight_min, 100);
    EXPECT_EQ(f[0].weight_max, 900);
    EXPECT_TRUE(f[0].italic);
    EXPECT_EQ(f[0].sources, (std::vector<std::string>{"c.woff2?v=1", "d.ttf"}));
}

TEST(FontFace, UnicodeRanges) {
    const auto f = facesOf("@font-face{font-family:a;src:url(a);unicode-range:U+26,u+0-7F,U+0025-00FF,U+4??,U+110000-120000,bad}");
    ASSERT_EQ(f.size(), 1u);
    const std::vector<std::pair<uint32_t, uint32_t>> want{{0x26, 0x26}, {0, 0x7F}, {0x25, 0xFF}, {0x400, 0x4FF}};
    EXPECT_EQ(f[0].ranges, want);
}

TEST(FontFace, WhatCantBeUsedIsDropped) {
    EXPECT_TRUE(facesOf("@font-face{src:url(a)}").empty());
    EXPECT_TRUE(facesOf("@font-face{font-family:a}").empty());
    EXPECT_TRUE(facesOf("@font-face{font-family:a;src:local(b)}").empty());
    EXPECT_TRUE(facesOf("@font-face{font-family:a;src:url(a.eot)}").empty());
}

TEST(FontFace, ObeysMedia) {
    const std::string css = "@media (max-width:500px){@font-face{font-family:a;src:url(a)}}";
    EXPECT_TRUE(facesOf(css, 800).empty());
    EXPECT_EQ(facesOf(css, 400).size(), 1u);
}

// Capped, but well past what fonts split by unicode-range need (hani.co.kr: Pretendard's
// 828 faces after Noto Serif KR's 840).
TEST(FontFace, ManyAreCapped) {
    std::string css;
    for (int i = 0; i < 6000; ++i) css += "@font-face{font-family:a;src:url(a)}";
    EXPECT_LE(facesOf(css).size(), 4096u);
    EXPECT_GE(facesOf(css).size(), 2000u);
}

TEST(Colors, CalcInTheChannels) {
    // JetBrains' buttons: rgb(calc(255 - 1 * 230), ...) (their var()s already in), and the
    // last channel's calc() before the alpha's "/" isn't divided by it.
    const auto c = [](const std::string& v) {
        Color out{1, 2, 3, 4};
        EXPECT_TRUE(parseColor(css::tokenize(v), Color{9, 9, 9, 255}, out)) << v;
        return out;
    };
    EXPECT_EQ(c("rgb(calc(255 - 1*230), calc(10 + 5), 3)"), (Color{25, 15, 3, 255}));
    EXPECT_EQ(c("rgb(255 255 calc(25 + 1*230) / .5)"), (Color{255, 255, 255, 128}));
    EXPECT_EQ(c("rgb(1 2 3 / calc(0.5 * 1))"), (Color{1, 2, 3, 128}));
    EXPECT_EQ(c("rgba(calc(100 + 100),0,0,calc(1 - .5))"), (Color{200, 0, 0, 128}));
    EXPECT_EQ(c("hsl(calc(60 * 2) 50% 50%)"), (Color{64, 191, 64, 255}));
    EXPECT_EQ(c("rgb(min(300, 100) max(1, 2) clamp(0, 5, 3))"), (Color{100, 2, 3, 255}));
}

TEST(Color, LightDarkTakesTheLight) {
    Color c;
    EXPECT_TRUE(parseColor(css::tokenize("light-dark(#102030, rgb(1,2,3))"), Color{}, c));
    EXPECT_EQ(c, (Color{0x10, 0x20, 0x30, 255}));
    EXPECT_TRUE(parseColor(css::tokenize("light-dark(rgb(1,2,3), red)"), Color{}, c));
    EXPECT_EQ(c, (Color{1, 2, 3, 255}));
    EXPECT_FALSE(parseColor(css::tokenize("light-dark(red"), Color{}, c));
    EXPECT_FALSE(parseColor(css::tokenize("light-dark(light-dark(red,blue),blue)"), Color{}, c));
}

// The colour stays: layout draws it through the mask's image (Layout.MaskTintsTheBackgroundColour).
TEST(Mask, AMaskedColourIsKeptForTheMask) {
    const auto doc = parseHtml("<!doctype html><div id=a style='background:red;mask-image:url(x.svg)'></div><div id=b style='background:red;mask:none'></div><div id=c style='background:red'></div>");
    const StyledDocument styles(*doc, {800, 600});
    const auto find = [&](const char* id) {
        std::vector<const Node*> todo{doc->root()};
        while (!todo.empty()) {
            const Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) return n;
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
        return static_cast<const Node*>(nullptr);
    };
    EXPECT_TRUE(styles.styleOf(find("a"))->masked);
    EXPECT_TRUE(styles.styleOf(find("a"))->background.visible());
    EXPECT_FALSE(styles.styleOf(find("b"))->masked);
    EXPECT_TRUE(styles.styleOf(find("b"))->background.visible());
    EXPECT_TRUE(styles.styleOf(find("c"))->background.visible());
}

TEST(Mask, TwoOpaqueLayersThatExcludeEachOtherAreARing) {
    // The gradient-border idiom: one layer on the content box, one on the border box, xor.
    const auto doc = parseHtml("<!doctype html>"
        "<div id=a style='-webkit-mask-image:linear-gradient(#fff 0 0),linear-gradient(#fff 0 0);-webkit-mask-clip:content-box,border-box;-webkit-mask-composite:xor'></div>"
        "<div id=b style='mask:linear-gradient(#000 0 0) padding-box,linear-gradient(#000 0 0);mask-composite:exclude'></div>"
        "<div id=c style='-webkit-mask-image:linear-gradient(#fff 0 0),linear-gradient(#fff 0 0);-webkit-mask-clip:content-box,border-box'></div>"
        "<div id=d style='mask-image:linear-gradient(#fff,transparent),linear-gradient(#fff 0 0);mask-clip:content-box,border-box;mask-composite:exclude'></div>");
    const StyledDocument styles(*doc, {800, 600});
    const auto find = [&](const char* id) {
        std::vector<const Node*> todo{doc->root()};
        while (!todo.empty()) {
            const Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) return n;
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
        return static_cast<const Node*>(nullptr);
    };
    EXPECT_EQ(styles.styleOf(find("a"))->mask_ring, 1 + static_cast<int>(BackgroundBox::Content));
    EXPECT_EQ(styles.styleOf(find("b"))->mask_ring, 1 + static_cast<int>(BackgroundBox::Padding));
    EXPECT_EQ(styles.styleOf(find("c"))->mask_ring, 0);   // added, not excluded: all of it shows
    EXPECT_EQ(styles.styleOf(find("d"))->mask_ring, 0);   // a fading layer isn't a ring
}

TEST(Values, LogicalPropertiesAreTheirPhysicalOnes) {
    const auto s = style("<style>#a{margin-left:0;margin-inline-start:20px;padding-block-end:3px;inline-size:50px;max-block-size:9px;"
                         "border-inline-end:2px solid red;inset-inline-start:4px;inset-block:1px 2px}#b{inset:5px}</style><div id=a></div><div id=b></div>");
    EXPECT_FLOAT_EQ(s.of("a").margin[Left].px, 20);
    EXPECT_FLOAT_EQ(s.of("a").padding[Bottom].px, 3);
    EXPECT_FLOAT_EQ(s.of("a").width.px, 50);
    EXPECT_FLOAT_EQ(s.of("a").max_height.px, 9);
    EXPECT_FLOAT_EQ(s.of("a").border_width[Right], 2);
    EXPECT_FLOAT_EQ(s.of("a").offset[Left].px, 4);
    EXPECT_FLOAT_EQ(s.of("a").offset[Top].px, 1);
    EXPECT_FLOAT_EQ(s.of("a").offset[Bottom].px, 2);
    EXPECT_FLOAT_EQ(s.of("b").offset[Right].px, 5);
}

TEST(Sheets, ImportsKeepToTheirConditions) {
    const auto loader = [](const std::string& href) -> std::string {
        if (href == "all.css") return "@import url(light.css); @import url('dark.css') (prefers-color-scheme: dark);"
                                      "@import \"print.css\" print; @import 'layered.css' layer(base) screen;"
                                      "@import 'nosupport.css' supports(display: nonsense-value);";
        if (href == "light.css") return "#a{color:red}";
        if (href == "dark.css") return "#a{color:blue}";
        if (href == "print.css") return "#b{color:blue}";
        if (href == "layered.css") return "#c{color:red}";
        if (href == "nosupport.css") return "#c{color:blue}";
        return {};
    };
    const auto s = style("<link rel=stylesheet href=all.css><div id=a></div><div id=b></div><div id=c></div>", loader);
    EXPECT_EQ(s.of("a").color, kRed);
    EXPECT_EQ(s.of("b").color, (Color{0, 0, 0, 255}));
    EXPECT_EQ(s.of("c").color, kRed);
}

TEST(Display, NoscriptHidesOnlyWhereScriptsRun) {
    const auto with = parseHtml("<p><noscript id=n><b>no js</b></noscript></p>", ParseOptions{.scripting = true});
    const StyledDocument styled(*with, css::MediaContext{800, 600});
    const Node* n = nullptr;
    std::vector<const Node*> todo{with->root()};
    while (!todo.empty()) {
        const Node* c = todo.back();
        todo.pop_back();
        if (const std::string* id = c->attr("id"); id && *id == "n") n = c;
        for (const Node* k : c->children) todo.push_back(k);
    }
    ASSERT_TRUE(n);
    ASSERT_TRUE(styled.styleOf(n));
    EXPECT_EQ(styled.styleOf(n)->display, Display::None);
    const auto s = style("<p><noscript id=n><b>no js</b></noscript></p>");   // no scripting: shown
    EXPECT_NE(s.of("n").display, Display::None);
}

TEST(Sheets, RulesInsertedIntoAStyleElementApply) {
    auto doc = parseHtml("<style id=s>#a{color:red}</style><div id=a></div><div id=b></div>");
    Node* st = nullptr;
    std::vector<Node*> todo{doc->root()};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (const std::string* id = n->attr("id"); id && *id == "s") st = n;
        for (Node* c : n->children) todo.push_back(c);
    }
    ASSERT_TRUE(st);
    st->makeRare().adopted_css = {std::make_shared<const std::string>("#b{color:blue}"), std::make_shared<const std::string>("#a{color:blue}")};
    const StyledDocument styled(*doc, css::MediaContext{800, 600});
    const auto colorOf = [&](const char* id) {
        std::vector<const Node*> t{doc->root()};
        while (!t.empty()) {
            const Node* n = t.back();
            t.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) return styled.styleOf(n)->color;
            for (const Node* c : n->children) t.push_back(c);
        }
        return Color{};
    };
    EXPECT_EQ(colorOf("b"), kBlue);
    EXPECT_EQ(colorOf("a"), kBlue);   // after the element's own text
}

TEST(Selectors, CheckedFollowsTheControlsState) {
    auto doc = parseHtml("<style>:checked + b{color:red} option:checked{color:blue}</style>"
                         "<input type=radio name=g id=r1 checked><b id=a></b><input type=radio name=g id=r2><b id=b></b>"
                         "<select id=s><option id=o1 selected>1<option id=o2>2</select>");
    const auto find = [&](const char* id) {
        std::vector<Node*> todo{doc->root()};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) return n;
            for (Node* c : n->children) todo.push_back(c);
        }
        return static_cast<Node*>(nullptr);
    };
    FormState forms;
    forms.setChecked(find("r2"), true);   // as a click or a script would
    forms.select(find("s"), 1);
    const StyledDocument styled(*doc, css::MediaContext{800, 600}, {}, {}, &forms);
    EXPECT_NE(styled.styleOf(find("a"))->color, kRed);
    EXPECT_EQ(styled.styleOf(find("b"))->color, kRed);
    EXPECT_EQ(styled.styleOf(find("o2"))->color, kBlue);
    EXPECT_NE(styled.styleOf(find("o1"))->color, kBlue);
}

TEST(Selectors, PlaceholderShownWhileTheFieldIsEmpty) {
    // htmx.org's search box: narrow till typed in (.search-box:not(:placeholder-shown)).
    auto doc = parseHtml("<style>input, textarea{color:red} :placeholder-shown{color:blue}</style>"
                         "<input id=a placeholder=x><input id=b placeholder=x value=v><input id=c><textarea id=d placeholder=y></textarea>"
                         "<input id=e placeholder=x>");
    const auto find = [&](const char* id) {
        std::vector<Node*> todo{doc->root()};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) return n;
            for (Node* c : n->children) todo.push_back(c);
        }
        return static_cast<Node*>(nullptr);
    };
    FormState forms;
    forms.setValue(find("e"), "typed");
    const StyledDocument styled(*doc, css::MediaContext{800, 600}, {}, {}, &forms);
    EXPECT_EQ(styled.styleOf(find("a"))->color, kBlue);
    EXPECT_EQ(styled.styleOf(find("b"))->color, kRed);
    EXPECT_EQ(styled.styleOf(find("c"))->color, kRed);
    EXPECT_EQ(styled.styleOf(find("d"))->color, kBlue);
    EXPECT_EQ(styled.styleOf(find("e"))->color, kRed);
}

TEST(Pseudo, PlaceholderHasItsOwnStyle) {
    auto doc = parseHtml("<style>.t::placeholder{color:transparent} .o::placeholder{opacity:0} .f::placeholder{font-style:italic}</style>"
                         "<input id=a placeholder=x class=t><textarea id=b placeholder=y class=o></textarea><input id=c placeholder=z class=f><input id=d>");
    StyledDocument styles(*doc, css::MediaContext{800, 600});
    const auto byId = [&](const char* id) {
        const Node* found = nullptr;
        std::vector<const Node*> todo{doc->root()};
        while (!todo.empty() && !found) {
            const Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) found = n;
            for (const Node* k : n->children) todo.push_back(k);
        }
        return found;
    };
    ASSERT_NE(styles.placeholderOf(byId("a")), nullptr);
    EXPECT_EQ(styles.placeholderOf(byId("a"))->color.a, 0);
    EXPECT_FLOAT_EQ(styles.placeholderOf(byId("b"))->opacity, 0);
    EXPECT_EQ(styles.placeholderOf(byId("c"))->color.r, 0x75);   // the UA's grey stays
    EXPECT_EQ(styles.placeholderOf(byId("d")), nullptr);          // no placeholder, no style
}

TEST(Filter, FunctionsInOrder) {
    const auto s = style("<div id=a style='filter: blur(6px) grayscale(50%) invert() hue-rotate(90deg) brightness(2)'></div>"
                         "<div id=b style='filter: none'></div><div id=c style='filter: blur(2px) nonsense(1)'></div>"
                         "<div id=d style='filter: drop-shadow(0 0 2px red) sepia(3)'></div>");
    const auto& a = s.of("a");
    ASSERT_TRUE(a.filter);
    ASSERT_EQ(a.filter->size(), 5u);
    EXPECT_EQ((*a.filter)[0].kind, Filter::Kind::Blur);
    EXPECT_FLOAT_EQ((*a.filter)[0].amount, 6);
    EXPECT_FLOAT_EQ((*a.filter)[1].amount, 0.5f);
    EXPECT_FLOAT_EQ((*a.filter)[2].amount, 1);
    EXPECT_FLOAT_EQ((*a.filter)[3].amount, 90);
    EXPECT_FLOAT_EQ((*a.filter)[4].amount, 2);   // brightness may go past 100%
    EXPECT_FALSE(s.of("b").filter);
    EXPECT_FALSE(s.of("c").filter);               // a function it doesn't know drops the declaration
    ASSERT_TRUE(s.of("d").filter);
    ASSERT_EQ(s.of("d").filter->size(), 2u);      // a drop-shadow, then sepia clamped
    const Filter& shadow = (*s.of("d").filter)[0];
    EXPECT_EQ(shadow.kind, Filter::Kind::DropShadow);
    EXPECT_FLOAT_EQ(shadow.amount, 2);
    EXPECT_EQ(shadow.color, (Color{255, 0, 0, 255}));
    EXPECT_FLOAT_EQ((*s.of("d").filter)[1].amount, 1);
}

TEST(Filter, DropShadowEitherWayRound) {
    // Colour first or last, two lengths or three; without one, the element's colour.
    const auto s = style("<div id=a style='filter: drop-shadow(rgb(0 0 255 / 50%) 3px -4px 5px)'></div>"
                         "<div id=b style='color: lime; filter: drop-shadow(1px 2px)'></div>"
                         "<div id=c style='filter: drop-shadow(1px)'></div>");
    ASSERT_TRUE(s.of("a").filter);
    const Filter& a = (*s.of("a").filter)[0];
    EXPECT_FLOAT_EQ(a.dx, 3);
    EXPECT_FLOAT_EQ(a.dy, -4);
    EXPECT_FLOAT_EQ(a.amount, 5);
    EXPECT_EQ(a.color, (Color{0, 0, 255, 128}));
    ASSERT_TRUE(s.of("b").filter);
    EXPECT_EQ((*s.of("b").filter)[0].color, (Color{0, 255, 0, 255}));
    EXPECT_FLOAT_EQ((*s.of("b").filter)[0].amount, 0);
    EXPECT_FALSE(s.of("c").filter);   // one length: not a shadow, the declaration dropped
}

TEST(Selectors, HasLooksInsideAndAfter) {
    auto doc = parseHtml("<style>div{color:#000} .a:has(> i){color:#f00} .b:has(em b){color:#0f0} .c:has(+ p){color:#00f}"
                         " .d:has(~ .x, nope){color:#fff} .e:has(i){color:#f0f}</style>"
                         "<div id=a class=a><i></i></div><div id=a2 class=a><span><i></i></span></div>"
                         "<div id=b class=b><em><span><b></b></span></em></div>"
                         "<div id=c class=c></div><p></p><div id=d class=d></div><span></span><span class=x></span>"
                         "<div id=e class=e></div><i></i>");
    StyledDocument styles(*doc, css::MediaContext{800, 600});
    const auto color = [&](const char* id) {
        const Node* found = nullptr;
        std::vector<const Node*> todo{doc->root()};
        while (!todo.empty() && !found) {
            const Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) found = n;
            for (const Node* k : n->children) todo.push_back(k);
        }
        const Color c = styles.styleOf(found)->color;
        return (c.r << 16) | (c.g << 8) | c.b;
    };
    EXPECT_EQ(color("a"), 0xff0000);
    EXPECT_EQ(color("a2"), 0);          // not a child
    EXPECT_EQ(color("b"), 0x00ff00);
    EXPECT_EQ(color("c"), 0x0000ff);
    EXPECT_EQ(color("d"), 0xffffff);
    EXPECT_EQ(color("e"), 0);           // its <i> is a sibling, not inside
}

// :has() of an ID is looked up by the ID: under the element or not, with what comes
// before it in the argument, and with the ID twice in the page.
TEST(Selectors, HasOfAnId) {
    auto doc = parseHtml("<style>div{color:#000} .f:has(#t){color:#f00} .g:has(> #u){color:#0f0} .h:has(.k #v){color:#00f}"
                         " .m:has(#w){color:#fff} .n:has(#nowhere){color:#f0f}</style>"
                         "<div id=f1 class=f><p><b id=t></b></p></div><div id=f2 class=f></div>"
                         "<div id=g1 class=g><i id=u></i></div><div id=g2 class=g><p><i id=u></i></p></div>"
                         "<div id=h1 class=h><p class=k><i id=v></i></p></div><div id=h2 class=h><p><i id=v></i></p></div>"
                         "<span id=w></span><div id=m1 class=m><span id=w></span></div><div id=m2 class=m></div>"
                         "<div id=n1 class=n><b></b></div>");
    StyledDocument styles(*doc, css::MediaContext{800, 600});
    const auto color = [&](const char* id) {
        const Node* found = nullptr;
        std::vector<const Node*> todo{doc->root()};
        while (!todo.empty() && !found) {
            const Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) found = n;
            for (auto it = n->children.rbegin(); it != n->children.rend(); ++it) todo.push_back(*it);
        }
        const Color c = styles.styleOf(found)->color;
        return (c.r << 16) | (c.g << 8) | c.b;
    };
    EXPECT_EQ(color("f1"), 0xff0000);
    EXPECT_EQ(color("f2"), 0);          // the #t is in another
    EXPECT_EQ(color("g1"), 0x00ff00);
    EXPECT_EQ(color("g2"), 0);          // not a child
    EXPECT_EQ(color("h1"), 0x0000ff);
    EXPECT_EQ(color("h2"), 0);          // no .k on the way
    EXPECT_EQ(color("m1"), 0xffffff);   // the second #w, inside it
    EXPECT_EQ(color("m2"), 0);
    EXPECT_EQ(color("n1"), 0);
}

TEST(Selectors, NestedRulesApply) {
    // velog.io's CSS modules: .Header_block{.Header_inner{display:flex}} and the like.
    auto doc = parseHtml("<style>.a{color:#f00; .b{color:#0f0} &.c{color:#00f} > i{color:#fff} &:hover{color:#123}"
                         " @media (min-width: 100px){color:#0ff; .d{color:#f0f}} @media (max-width: 10px){.e{color:#ff0}} margin-left:3px}"
                         ".x, .y{ .z{color:#808080} }</style>"
                         "<div id=a class=a><p id=b class=b></p><i id=i></i><p id=e class=e></p></div><div id=c class='a c'></div>"
                         "<div id=d class=a><p class=d id=dd></p></div><div class=y><b id=z class=z></b></div>");
    StyledDocument styles(*doc, css::MediaContext{800, 600});
    const auto color = [&](const char* id) {
        std::vector<const Node*> todo{doc->root()};
        const Node* found = nullptr;
        while (!todo.empty() && !found) {
            const Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) found = n;
            for (const Node* k : n->children) todo.push_back(k);
        }
        const Color c = styles.styleOf(found)->color;
        return (c.r << 16) | (c.g << 8) | c.b;
    };
    EXPECT_EQ(color("a"), 0x00ffff);   // the nested @media's declaration, later than color:#f00
    EXPECT_EQ(color("b"), 0x00ff00);
    EXPECT_EQ(color("c"), 0x0000ff);
    EXPECT_EQ(color("i"), 0xffffff);
    EXPECT_EQ(color("dd"), 0xff00ff);
    EXPECT_EQ(color("e"), 0x00ffff);   // the @media that doesn't hold: inherits a's
    EXPECT_EQ(color("z"), 0x808080);
    EXPECT_FLOAT_EQ(styles.styleOf(doc->root()->children.back()->children.back()->children.front())->margin[3].px, 3);   // after the nested rules
}

// Styles kept from the last time (StyledDocument's `previous`) must be what styling
// afresh gives, whatever changed: an element's own attributes, a sibling, an ancestor,
// something a :has() looks for, the children an :empty or :first-child sees.
namespace {

void expectSameAsFresh(const Document& doc, const StyledDocument& kept, const char* step) {
    const StyledDocument fresh(doc, css::MediaContext{800, 600});
    std::vector<const Node*> todo{doc.root()};
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        todo.insert(todo.end(), n->children.begin(), n->children.end());
        if (!n->isElement()) continue;
        const ComputedStyle* a = kept.styleOf(n);
        const ComputedStyle* b = fresh.styleOf(n);
        ASSERT_EQ(a == nullptr, b == nullptr) << step << " <" << n->name << ">";
        if (!a) continue;
        const std::string* id = n->attr("id");
        EXPECT_EQ(a->color, b->color) << step << " #" << (id ? *id : n->name);
        EXPECT_EQ(a->display, b->display) << step << " #" << (id ? *id : n->name);
        EXPECT_EQ(a->font_size, b->font_size) << step << " #" << (id ? *id : n->name);
        ASSERT_EQ(!a->animations, !b->animations) << step << " #" << (id ? *id : n->name);
        if (!a->animations) continue;
        ASSERT_EQ(a->animations->size(), b->animations->size()) << step << " #" << (id ? *id : n->name);
        for (size_t i = 0; i < a->animations->size(); ++i) {
            const AnimationSpec &p = (*a->animations)[i], &q = (*b->animations)[i];
            EXPECT_EQ(p.name, q.name) << step << " #" << (id ? *id : n->name);
            ASSERT_EQ(p.frames->size(), q.frames->size()) << step << " #" << (id ? *id : n->name);
            for (size_t f = 0; f < p.frames->size(); ++f) EXPECT_EQ((*p.frames)[f].style->opacity, (*q.frames)[f].style->opacity) << step << " #" << (id ? *id : n->name);
        }
    }
}

Node* elementById(Document& doc, const std::string& id) {
    std::vector<Node*> todo{doc.root()};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (const std::string* v = n->attr("id"); v && *v == id) return n;
        todo.insert(todo.end(), n->children.begin(), n->children.end());
    }
    return nullptr;
}

void setAttribute(Node* n, const std::string& name, const std::string& value) {
    for (auto& a : n->attrs)
        if (a.name == name) {
            a.value = value;
            return;
        }
    n->attrs.push_back({name, value});
}

}  // namespace

TEST(Restyle, KeptStylesMatchStylingAfresh) {
    auto doc = parseHtml(R"(<!doctype html><style>
        .on { color: rgb(200, 0, 0) }
        .on p { color: rgb(0, 0, 200); font-size: 30px }
        li + li.x { color: rgb(0, 150, 0) }
        li:first-child { font-size: 11px }
        div:has(.flag) { color: rgb(1, 2, 3) }
        span:empty { display: block }
        .hide { display: none }
        html { font-size: 10px }
        .rem { font-size: 2rem }
      </style>
      <div id=box><section><p id=para>text</p></section></div>
      <ul id=list><li id=a>a</li><li id=b>b</li><li id=c>c</li></ul>
      <div id=hasbox><em><span id=deep>x</span></em></div>
      <span id=e></span>)");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto again = [&](const char* step) {
        styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                  StyledDocument::ChMeasure{}, nullptr, styles.get());
        expectSameAsFresh(*doc, *styles, step);
    };
    again("nothing changed");
    setAttribute(elementById(*doc, "e"), "class", "rem");
    again("a rem font size, the root's style kept");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "e"))->font_size, 20);
    setAttribute(elementById(*doc, "box"), "class", "on");
    again("an ancestor's class");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "para"))->color, (Color{0, 0, 200, 255}));
    setAttribute(elementById(*doc, "b"), "class", "x");
    again("a sibling combinator's subject");
    Node* list = elementById(*doc, "list");
    list->remove(elementById(*doc, "a"));
    again("a first child removed");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "b"))->font_size, 11);
    setAttribute(elementById(*doc, "deep"), "class", "flag");
    again("what a :has() looks for, deep inside");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "hasbox"))->color, (Color{1, 2, 3, 255}));
    Node* text = doc->make(NodeType::Text);
    text->data = "now not empty";
    elementById(*doc, "e")->append(text);
    again("an :empty element given text");
    setAttribute(elementById(*doc, "box"), "class", "on hide");
    again("an ancestor hidden");
    setAttribute(elementById(*doc, "box"), "class", "");
    again("and shown again");
    for (int i = 0; i < 12; ++i) {
        setAttribute(elementById(*doc, "c"), "class", i % 2 ? "x" : "");
        again("many generations of kept styles");
    }
}

TEST(Values, LightDarkAnywhereIsTheLightOne) {
    auto s = style(R"(<style>
        :root { --bar: light-dark(linear-gradient(90deg, #00a69c, #28b472), #000) }
        #g { background: var(--bar) }
        #c { background-color: light-dark(rgb(1, 2, 3), black) }
        #w { width: light-dark(120px, 10px) }
      </style><div id=g></div><div id=c></div><div id=w></div>)");
    EXPECT_TRUE(s.of("g").background_layers != nullptr);
    EXPECT_EQ(s.of("c").background, (Color{1, 2, 3, 255}));
    EXPECT_EQ(s.of("w").width.px, 120);
}

TEST(Restyle, HasAnchoredByAnAttribute) {
    auto doc = parseHtml(R"(<!doctype html><style>
        [data-k="card"]:has(.flag) { color: rgb(4, 5, 6) }
        [data-k="card"]:has(.flag) p { font-size: 25px }
      </style>
      <div id=card data-k=card><section><p id=para>x</p><span id=deep>y</span></section></div>
      <div id=other data-k=other><span id=o>z</span></div>)");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto again = [&](const char* step) {
        styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                  StyledDocument::ChMeasure{}, nullptr, styles.get());
        expectSameAsFresh(*doc, *styles, step);
    };
    again("nothing changed");
    setAttribute(elementById(*doc, "deep"), "class", "flag");
    again("a flag deep inside the card");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "card"))->color, (Color{4, 5, 6, 255}));
    EXPECT_EQ(styles->styleOf(elementById(*doc, "para"))->font_size, 25);
    setAttribute(elementById(*doc, "deep"), "class", "");
    again("and gone again");
    setAttribute(elementById(*doc, "o"), "class", "flag");
    again("a flag in another card");
    EXPECT_NE(styles->styleOf(elementById(*doc, "other"))->color, (Color{4, 5, 6, 255}));
}

// A style attribute setting only the element's own box (a carousel's width) restyles it,
// not what's in it; one its children can see does.
TEST(Restyle, AnOwnBoxStyleAttributeKeepsTheChildren) {
    const auto restyler = [](std::unique_ptr<Document>& doc, std::unique_ptr<StyledDocument>& styles) {
        return [&](const char* step) {
            styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                      StyledDocument::ChMeasure{}, nullptr, styles.get());
            expectSameAsFresh(*doc, *styles, step);
        };
    };
    auto doc = parseHtml(R"(<!doctype html><style>.slide b { color: rgb(1, 2, 3) }</style>
      <div id=slide class=slide><p><b id=b>b</b></p></div>)");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto again = restyler(doc, styles);
    again("nothing changed");
    const ComputedStyle* b = styles->styleOf(elementById(*doc, "b"));
    setAttribute(elementById(*doc, "slide"), "style", "width: 1240px; transform: translate3d(-10px, 0, 0)");
    again("its width and transform");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "b")), b);   // kept
    setAttribute(elementById(*doc, "slide"), "style", "");
    again("cleared");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "b")), b);
    setAttribute(elementById(*doc, "slide"), "style", "width: 10px; color: rgb(9, 9, 9)");
    again("and a color, which its children inherit");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "b"))->color, (Color{1, 2, 3, 255}));

    // Something has `inherit` for one of those (by its shorthand): children see them all.
    auto doc2 = parseHtml(R"(<!doctype html><style>.wide i { display: block; margin: inherit }</style>
      <div id=wide class=wide><i id=i>i</i></div>)");
    auto styles2 = std::make_unique<StyledDocument>(*doc2, css::MediaContext{800, 600});
    const auto again2 = restyler(doc2, styles2);
    setAttribute(elementById(*doc2, "wide"), "style", "margin-top: 30px");
    again2("a margin, inherited");
    EXPECT_EQ(styles2->styleOf(elementById(*doc2, "i"))->margin[0].px, 30);
    setAttribute(elementById(*doc2, "wide"), "style", "margin-top: 20px");
    again2("another");
    EXPECT_EQ(styles2->styleOf(elementById(*doc2, "i"))->margin[0].px, 20);

    // But only those: a width inherited somewhere leaves a margin unseen (espn.com's leagues).
    auto doc3 = parseHtml(R"(<!doctype html><style>.w i { display: block; width: inherit } .l b { color: rgb(1, 2, 3) }
        .box em { position: absolute; left: inherit }</style>
      <div id=l class="l w"><p><b id=b>b</b><i id=i>i</i></p></div><div id=box class=box><em id=em>e</em></div>)");
    auto styles3 = std::make_unique<StyledDocument>(*doc3, css::MediaContext{800, 600});
    const auto again3 = restyler(doc3, styles3);
    again3("nothing changed");
    const ComputedStyle* b3 = styles3->styleOf(elementById(*doc3, "b"));
    setAttribute(elementById(*doc3, "l"), "style", "margin-left: -120px");
    again3("a margin, not inherited anywhere");
    EXPECT_EQ(styles3->styleOf(elementById(*doc3, "b")), b3);   // kept
    setAttribute(elementById(*doc3, "l"), "style", "");
    again3("cleared");
    EXPECT_EQ(styles3->styleOf(elementById(*doc3, "b")), b3);
    setAttribute(elementById(*doc3, "box"), "style", "position: relative; inset: 7px");
    again3("left, through inset");
    EXPECT_EQ(styles3->styleOf(elementById(*doc3, "em"))->offset[3].px, 7);
    setAttribute(elementById(*doc3, "l"), "style", "overflow: hidden; background: red; margin-left: -60px");
    again3("an overflow and a background beside it, nothing anyone inherits");
    EXPECT_EQ(styles3->styleOf(elementById(*doc3, "b")), b3);

    // A border inherited somewhere: all the border's longhands and shorthands are seen.
    auto doc4 = parseHtml(R"(<!doctype html><style>.f u { display: block; border: 1px solid; border-color: inherit }</style>
      <div id=f class=f><u id=u>u</u></div>)");
    auto styles4 = std::make_unique<StyledDocument>(*doc4, css::MediaContext{800, 600});
    const auto again4 = restyler(doc4, styles4);
    setAttribute(elementById(*doc4, "f"), "style", "border-top: 2px solid rgb(0, 128, 0)");
    again4("a border, inherited");
    EXPECT_EQ(styles4->styleOf(elementById(*doc4, "u"))->border_color[0], (Color{0, 128, 0, 255}));

    // Inherited by a rule about some elements only: seen by the children those are only.
    auto doc5 = parseHtml(R"(<!doctype html><style>.tabs { overflow: inherit } b { color: rgb(1, 2, 3) }</style>
      <ul id=list><li id=li><b id=b>b</b></li></ul><div id=bar><div id=tabs class=tabs>t</div></div>)");
    auto styles5 = std::make_unique<StyledDocument>(*doc5, css::MediaContext{800, 600});
    const auto again5 = restyler(doc5, styles5);
    again5("nothing changed");
    const ComputedStyle* li5 = styles5->styleOf(elementById(*doc5, "li"));
    setAttribute(elementById(*doc5, "list"), "style", "overflow: hidden; margin-left: 4px");
    again5("an overflow where no child takes it");
    EXPECT_EQ(styles5->styleOf(elementById(*doc5, "li")), li5);   // kept
    setAttribute(elementById(*doc5, "bar"), "style", "overflow: hidden");
    again5("where one does");
    EXPECT_TRUE(styles5->styleOf(elementById(*doc5, "tabs"))->overflow_clip);
}

// A selector asking about a style attribute of an ancestor asks it of those its compound
// names only: another element's style attribute, all its own box, keeps what's in it
// (espn.com's `.strip-group[style="display: none;"] li`, and its scoreboard's margins).
TEST(Restyle, AStyleAttributeAskedInContextOnlyOfItsCompound) {
    auto doc = parseHtml(R"(<!doctype html><style>.g[style="display: none;"] li { color: rgb(1, 2, 3) } li b { color: rgb(4, 5, 6) }
        .h + p { color: rgb(7, 8, 9) } .h[style] + p { color: rgb(9, 9, 9) }</style>
      <ul id=g class=g><li id=li><b id=b>b</b></li></ul><div id=h class=h></div><p id=p>p</p>)");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto again = [&](const char* step) {
        styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                  StyledDocument::ChMeasure{}, nullptr, styles.get());
        expectSameAsFresh(*doc, *styles, step);
    };
    again("nothing changed");
    const ComputedStyle* b = styles->styleOf(elementById(*doc, "b"));
    setAttribute(elementById(*doc, "li"), "style", "margin-left: -40px");
    again("an <li>'s margin");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "b")), b);   // kept
    setAttribute(elementById(*doc, "li"), "style", "");
    again("cleared");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "b")), b);
    setAttribute(elementById(*doc, "g"), "style", "display: none;");
    again("the one asked about");
    setAttribute(elementById(*doc, "g"), "style", "");
    again("and back");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "li"))->color, (Color{0, 0, 0, 255}));
    setAttribute(elementById(*doc, "h"), "style", "width: 3px");
    again("a sibling's, asked by +");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "p"))->color, (Color{9, 9, 9, 255}));
}

// One element's style by styling only it and its ancestors: as styling the whole page
// gives, kept parts and changed ones, and not done where that can't tell (display: none).
TEST(Restyle, AChainOfAncestorsStylesAsTheWholePage) {
    auto doc = parseHtml(R"(<!doctype html><style>
        html { font-size: 20px } .big p { font-size: 2rem } .red .x { color: rgb(200, 0, 0) }
        div:has(> .flag) .x { color: rgb(0, 0, 200) } .gone { display: none }
      </style>
      <div id=outer class=big><section id=mid><p id=p><span id=x class=x>x</span></p></section><b id=f></b></div>
      <div class=gone><i id=hidden>h</i></div>)");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto chainSameAsFresh = [&](const char* id, const char* step) {
        const Node* n = elementById(*doc, id);
        auto chain = StyledDocument::chainOf(n, *doc, css::MediaContext{800, 600}, {}, {}, nullptr, styles.get());
        ASSERT_TRUE(chain) << step;
        const StyledDocument fresh(*doc, css::MediaContext{800, 600});
        EXPECT_EQ(chain->styleOf(n)->color, fresh.styleOf(n)->color) << step;
        EXPECT_EQ(chain->styleOf(n)->font_size, fresh.styleOf(n)->font_size) << step;
    };
    chainSameAsFresh("x", "nothing changed");
    setAttribute(elementById(*doc, "mid"), "class", "red");
    chainSameAsFresh("x", "an ancestor's class");
    setAttribute(elementById(*doc, "f"), "class", "flag");
    chainSameAsFresh("x", "a :has() anchor's");
    chainSameAsFresh("p", "rem");
    EXPECT_FALSE(StyledDocument::chainOf(elementById(*doc, "hidden"), *doc, css::MediaContext{800, 600}, {}, {}, nullptr, styles.get())->styleOf(elementById(*doc, "hidden")));
}

// Only style attributes changed: the chain takes the ancestors above the first changed one
// as they were, and styles the rest as the whole page would (gsshop.com's Swiper asked each
// slide's style after setting another's: the whole chain was matched each time). Where a
// style attribute is asked about before or above something (~ and :has()), that something
// isn't taken as it was.
TEST(Restyle, AChainAfterStyleAttributesTakesWhatCantHaveChanged) {
    // Each change reaches the element asked about only through what it inherits: from an
    // ancestor after a sibling asked about (~), from a body that :has() something, from an
    // ancestor's own style attribute.
    auto doc = parseHtml(R"(<!doctype html><style>
        .wrap { font-size: 20px } #x[style*="blue"] ~ .after { color: rgb(0, 0, 200) }
        body:has(#y[style*="green"]) { color: rgb(0, 150, 0) }
      </style>
      <div class=wrap id=wrap><div id=x></div><div class=after><p id=t>t</p></div></div>
      <div id=y></div><div><p id=t2>t2</p></div>)");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto chainSameAsFresh = [&](const char* id, std::vector<const Node*> changed, const char* step) {
        const Node* n = elementById(*doc, id);
        auto chain = StyledDocument::chainOf(n, *doc, css::MediaContext{800, 600}, {}, {}, nullptr, styles.get(), true, &changed);
        ASSERT_TRUE(chain) << step;
        ASSERT_TRUE(chain->styleOf(n)) << step;
        const StyledDocument fresh(*doc, css::MediaContext{800, 600});
        EXPECT_EQ(chain->styleOf(n)->color, fresh.styleOf(n)->color) << step;
        EXPECT_EQ(chain->styleOf(n)->font_size, fresh.styleOf(n)->font_size) << step;
        EXPECT_EQ(chain->styleOf(n)->width.px, fresh.styleOf(n)->width.px) << step;
    };
    setAttribute(elementById(*doc, "t"), "style", "width: 7px");
    chainSameAsFresh("t", {elementById(*doc, "t")}, "its own");
    setAttribute(elementById(*doc, "x"), "style", "color: blue");
    chainSameAsFresh("t", {elementById(*doc, "x")}, "an ancestor's sibling before it, asked about");
    setAttribute(elementById(*doc, "y"), "style", "color: green");
    chainSameAsFresh("t2", {elementById(*doc, "y")}, "what a :has() above it looks for");
    setAttribute(elementById(*doc, "wrap"), "style", "font-size: 30px");
    chainSameAsFresh("t", {elementById(*doc, "wrap")}, "an ancestor's own");
}

// Siblings: one added after an element changes nothing of it, unless it can be asked
// about those after it (:last-child), and one added before does.
TEST(Restyle, SiblingsAddedAfterKeepWhatsBefore) {
    auto doc = parseHtml(R"(<!doctype html><style>
        li:last-child { color: rgb(1, 1, 1) } .a + .b { color: rgb(2, 2, 2) } p:first-child { font-size: 30px }
      </style>
      <div id=box><p id=p><i id=i>i</i></p><ul id=ul><li id=l1>1</li><li id=l2>2</li></ul></div>)");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto again = [&](const char* step) {
        styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                  StyledDocument::ChMeasure{}, nullptr, styles.get());
        expectSameAsFresh(*doc, *styles, step);
    };
    const auto element = [&](const char* tag, const char* cls) {
        Node* n = doc->make(NodeType::Element);
        n->name = tag;
        if (cls) setAttribute(n, "class", cls);
        return n;
    };
    again("nothing changed");
    const ComputedStyle* i = styles->styleOf(elementById(*doc, "i"));
    elementById(*doc, "box")->append(element("div", nullptr));
    again("a div after");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "i")), i);   // kept
    elementById(*doc, "ul")->append(element("li", nullptr));
    again("an li after the last");
    EXPECT_NE(styles->styleOf(elementById(*doc, "l2"))->color, (Color{1, 1, 1, 255}));
    Node* box = elementById(*doc, "box");
    box->insertBefore(element("span", "a"), box->children.front());
    again("one before the first");
    EXPECT_NE(styles->styleOf(elementById(*doc, "p"))->font_size, 30);
    setAttribute(elementById(*doc, "p"), "class", "b");
    again("and a + b");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "p"))->color, (Color{2, 2, 2, 255}));
}

TEST(Selectors, NthChildOfASelector) {
    auto doc = parseHtml(R"(<!doctype html><style>
        li:nth-child(2 of .x) { color: rgb(1, 2, 3) } li:nth-last-child(1 of .x) { font-size: 30px }
      </style><ul><li id=a class=x></li><li id=b></li><li id=c class=x></li><li id=d class=x></li><li id=e></li></ul>)");
    const StyledDocument styles(*doc, css::MediaContext{800, 600});
    EXPECT_EQ(styles.styleOf(elementById(*doc, "c"))->color, (Color{1, 2, 3, 255}));
    EXPECT_NE(styles.styleOf(elementById(*doc, "b"))->color, (Color{1, 2, 3, 255}));
    EXPECT_EQ(styles.styleOf(elementById(*doc, "d"))->font_size, 30);
    EXPECT_NE(styles.styleOf(elementById(*doc, "e"))->font_size, 30);
}

TEST(Values, RevertIsTheUserAgentsValue) {
    // A reset's `all: unset; display: revert` (toss.im's).
    auto doc = parseHtml(R"(<!doctype html><style>* { display: revert } div { display: inline } .r { display: revert }</style>
      <div id=d class=r></div><script id=s class=r></script><span id=p class=r></span>)");
    const StyledDocument styles(*doc, css::MediaContext{800, 600});
    EXPECT_EQ(styles.styleOf(elementById(*doc, "d"))->display, Display::Block);
    ASSERT_NE(styles.styleOf(elementById(*doc, "s")), nullptr);
    EXPECT_EQ(styles.styleOf(elementById(*doc, "s"))->display, Display::None);
    EXPECT_EQ(styles.styleOf(elementById(*doc, "p"))->display, Display::Inline);

    // all: unset drops what came before it; what comes after still counts.
    auto doc2 = parseHtml(R"(<!doctype html><style>a { color: rgb(0, 0, 238) } .u { all: unset; display: revert } .u.k { font-size: 30px }</style>
      <div style='color: rgb(1, 2, 3)'><a id=a class='u k' href=#>x</a><script id=s class=u></script></div>)");
    const StyledDocument styles2(*doc2, css::MediaContext{800, 600});
    EXPECT_EQ(styles2.styleOf(elementById(*doc2, "a"))->color, (Color{1, 2, 3, 255}));   // inherited, not the link's
    EXPECT_EQ(styles2.styleOf(elementById(*doc2, "a"))->font_size, 30);
    ASSERT_NE(styles2.styleOf(elementById(*doc2, "s")), nullptr);
    EXPECT_EQ(styles2.styleOf(elementById(*doc2, "s"))->display, Display::None);   // reverted past the unset
}

TEST(Values, TextDecorationInherits) {
    // Tailwind's preflight: a { color: inherit; text-decoration: inherit }.
    auto doc = parseHtml(R"(<!doctype html><style>a { text-decoration: inherit }</style>
      <div><a id=a href=#>x</a></div><u><a id=b href=#>y</a></u>)");
    const StyledDocument styles(*doc, css::MediaContext{800, 600});
    EXPECT_FALSE(styles.styleOf(elementById(*doc, "a"))->underline);
    EXPECT_TRUE(styles.styleOf(elementById(*doc, "b"))->underline);
}

// With :has() only of the element styled, a change under an anchor restyles the anchor,
// and its children only when what it matched changed (they inherit from it).
TEST(Restyle, UnderAHasAnchorOnlyTheAnchorRestyles) {
    auto doc = parseHtml(R"(<!doctype html><style>
        [data-k="card"]:has(.flag) { color: rgb(4, 5, 6) }
        .big { font-size: 30px }
        .box:has(.flag) i { font-size: 25px }
      </style>
      <div id=card data-k=card><section><p id=para>x</p></section><div><span id=deep>y</span></div></div>
      <div class=box><section><i id=it>i</i></section><b id=b>b</b></div>)");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto again = [&](const char* step) {
        styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                  StyledDocument::ChMeasure{}, nullptr, styles.get());
        expectSameAsFresh(*doc, *styles, step);
    };
    again("nothing changed");
    const ComputedStyle* para = styles->styleOf(elementById(*doc, "para"));
    setAttribute(elementById(*doc, "deep"), "class", "big");
    again("a change under the card that it doesn't match on");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "para")), para);   // kept
    EXPECT_EQ(styles->styleOf(elementById(*doc, "deep"))->font_size, 30);
    setAttribute(elementById(*doc, "deep"), "class", "big flag");
    again("one it does");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "para"))->color, (Color{4, 5, 6, 255}));
    setAttribute(elementById(*doc, "deep"), "class", "big");
    again("and back");
    EXPECT_NE(styles->styleOf(elementById(*doc, "para"))->color, (Color{4, 5, 6, 255}));
    // One asked for its descendants: those see what's under it.
    setAttribute(elementById(*doc, "b"), "class", "flag");
    again("a flag in the box");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "it"))->font_size, 25);
    setAttribute(elementById(*doc, "b"), "class", "");
    again("gone from the box");
    EXPECT_NE(styles->styleOf(elementById(*doc, "it"))->font_size, 25);
}

// A :host:has() in a shadow tree's sheet doesn't stop the page's styles being kept, and
// what it's asked for (the host, its shadow tree) follows what's in that tree; one in
// :host()'s argument never matches. (As Chromium has both.)
TEST(Restyle, AHostsHasIsAnchoredOnTheHost) {
    auto doc = parseHtml(R"(<!doctype html><p id=other>x</p>
      <x-card id=host><template shadowrootmode=open><style>
        :host:has(.flag) { color: rgb(4, 5, 6) }
        :host:has(.flag) b { font-size: 25px }
        :host(:has(.flag)) i { font-size: 27px }
      </style><b>b</b><i>i</i><slot></slot></template><section><span id=deep>y</span></section></x-card>)");
    attachDeclarativeShadowRoots(*doc);
    Node* host = elementById(*doc, "host");
    ASSERT_NE(host->shadow_root, nullptr);
    const auto inner = [&](const char* tag) -> Node* {
        for (Node* c : host->shadow_root->children)
            if (c->isElement() && c->name == tag) return c;
        return nullptr;
    };
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto again = [&](const char* step, float b) {
        styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                  StyledDocument::ChMeasure{}, nullptr, styles.get());
        expectSameAsFresh(*doc, *styles, step);
        EXPECT_EQ(styles->styleOf(inner("b"))->font_size, b) << step;
        EXPECT_EQ(styles->styleOf(inner("i"))->font_size, 16) << step;
        EXPECT_EQ(styles->styleOf(host)->color, b == 25 ? (Color{4, 5, 6, 255}) : (Color{0, 0, 0, 255})) << step;
    };
    const ComputedStyle* other = styles->styleOf(elementById(*doc, "other"));
    again("nothing changed", 16);
    EXPECT_EQ(styles->styleOf(elementById(*doc, "other")), other);   // kept
    setAttribute(elementById(*doc, "deep"), "class", "flag");
    again("in the light tree: not looked at", 16);
    setAttribute(inner("i"), "class", "flag");
    again("in the shadow tree", 25);
    setAttribute(inner("i"), "class", "");
    again("not any more", 16);
}

// Siblings alike but for what their shadow trees' :host rules and ::slotted ones say
// aren't styled as one.
TEST(Shadow, HostsDontShareStylesTheirHostRulesSetApart) {
    auto doc = parseHtml(R"(<!doctype html>
      <x-a><template shadowrootmode=open><style>:host { color: rgb(1, 1, 1) } ::slotted(u) { color: rgb(3, 3, 3) }</style><slot></slot></template><u>1</u></x-a>
      <x-a><template shadowrootmode=open><style>:host { color: rgb(2, 2, 2) }</style><slot></slot></template><u>2</u></x-a>)");
    attachDeclarativeShadowRoots(*doc);
    const StyledDocument styles(*doc, css::MediaContext{800, 600});
    std::vector<Color> hosts, slotted;
    std::vector<const Node*> todo{doc->root()};
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        todo.insert(todo.end(), n->children.rbegin(), n->children.rend());
        if (n->isElement() && n->name == "x-a") hosts.push_back(styles.styleOf(n)->color);
        if (n->isElement() && n->name == "u") slotted.push_back(styles.styleOf(n)->color);
    }
    EXPECT_EQ(hosts, (std::vector<Color>{{1, 1, 1, 255}, {2, 2, 2, 255}}));
    EXPECT_EQ(slotted, (std::vector<Color>{{3, 3, 3, 255}, {2, 2, 2, 255}}));
}

// :has() with nothing to tell its anchor by: what has what it looks for under it is one.
TEST(Restyle, AnAnchorlessHasGoesByWhatItLooksFor) {
    auto doc = parseHtml(R"(<!doctype html><style>
        :has(> .flag) { color: rgb(4, 5, 6) }
        :has([class*=Err]) i { font-size: 25px }
        :is(.a .b, .c):has(u) { font-size: 22px }
        .kin :has(+ .next) { font-size: 23px }
      </style>
      <p id=other><b id=bold>x</b></p>
      <div id=box><section id=sec><span id=deep>y</span></section><i id=it>i</i></div>
      <div class=a><div class=b id=b>t<em id=em>e</em></div></div>
      <div class=kin><s id=s>1</s><q id=q>2</q></div>)");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto again = [&](const char* step) {
        styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                  StyledDocument::ChMeasure{}, nullptr, styles.get());
        expectSameAsFresh(*doc, *styles, step);
    };
    const ComputedStyle* bold = styles->styleOf(elementById(*doc, "bold"));
    again("nothing changed");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "bold")), bold);   // kept
    setAttribute(elementById(*doc, "deep"), "class", "flag");
    again("a child to match");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "sec"))->color, (Color{4, 5, 6, 255}));
    bold = styles->styleOf(elementById(*doc, "bold"));   // (its ancestors have only now become anchors)
    again("nothing changed since");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "bold")), bold);
    setAttribute(elementById(*doc, "deep"), "class", "MyErr");
    again("for another element, and not for this one");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "it"))->font_size, 25);
    setAttribute(elementById(*doc, "deep"), "class", "");
    again("neither");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "it"))->font_size, 16);
    setAttribute(elementById(*doc, "q"), "class", "next");
    again("a sibling to match");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "s"))->font_size, 23);
    setAttribute(elementById(*doc, "q"), "class", "");
    again("not any more");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "s"))->font_size, 16);
}

// What's hovered, pressed and focused: what a rule asks it of restyles, and what's under that.
TEST(Restyle, StatesRestyleWhatTheyCanChange) {
    auto doc = parseHtml(R"(<!doctype html><style>
        .m:hover .d { font-size: 30px } a:active { color: rgb(1, 2, 3) } .f:focus-within { color: rgb(4, 5, 6) }
        .x:not(:hover) { font-size: 21px } .p:has(.k:hover) { font-size: 22px } .s:hover + i { font-size: 23px }
      </style><p id=other>o</p><div class=m id=m><b class=d id=d>x</b></div><a id=a>a</a><div class=f id=f><input id=q></div>
      <u class=x id=x>x</u><div class=p id=p><em class=k id=k>k</em></div><s class=s id=s>s</s><i id=i>i</i>)");
    FormState forms;
    const auto make = [&](const StyledDocument* previous) {
        return std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, &forms, previous);
    };
    auto styles = make(nullptr);
    EXPECT_TRUE(styles->statesMatter());
    const auto by = [&](const char* id) { return styles->styleOf(elementById(*doc, id)); };
    const ComputedStyle* other = by("other");
    int steps = 0;
    const auto go = [&](const char* step) {
        styles = make(styles.get());
        const auto fresh = make(nullptr);
        for (const char* id : {"other", "m", "d", "a", "f", "q", "x", "p", "k", "s", "i"}) {
            EXPECT_EQ(by(id)->font_size, fresh->styleOf(elementById(*doc, id))->font_size) << step << " " << id;
            EXPECT_EQ(by(id)->color, fresh->styleOf(elementById(*doc, id))->color) << step << " " << id;
        }
        if (++steps < 6) EXPECT_EQ(by("other"), other) << step;   // kept (and copied, after some generations)
    };
    forms.hovered = elementById(*doc, "d"); go("over the menu's child");
    EXPECT_EQ(by("d")->font_size, 30);
    forms.hovered = elementById(*doc, "other"); go("over something else");
    EXPECT_EQ(by("d")->font_size, 16);
    forms.hovered = elementById(*doc, "x"); go("not :not");
    EXPECT_EQ(by("x")->font_size, 16);
    forms.hovered = elementById(*doc, "k"); go("for what holds it");
    EXPECT_EQ(by("p")->font_size, 22);
    forms.hovered = elementById(*doc, "s"); go("for its sibling");
    EXPECT_EQ(by("i")->font_size, 23);
    forms.hovered = nullptr;
    forms.pressed = elementById(*doc, "a"); go("pressed");
    EXPECT_EQ(by("a")->color, (Color{1, 2, 3, 255}));
    forms.pressed = nullptr;
    forms.focused = elementById(*doc, "q"); go("focused");
    EXPECT_EQ(by("f")->color, (Color{4, 5, 6, 255}));
    forms.focused = nullptr; go("none of them");
    EXPECT_EQ(by("x")->font_size, 21);
}

// Transitions and animations, by the clock given them.
TEST(Motion, TransitionsGoFromWhatItWasAndTurnBack) {
    auto doc = parseHtml(R"(<!doctype html><style>
        #a { opacity: 1; width: 100px; color: rgb(0,0,0); transition: opacity 1s linear, width 2s linear 1s, color 0s }
        .on { opacity: 0 !important; width: 300px !important; color: rgb(9,9,9) !important }
        #b { width: auto; transition: all 1s } .wide { width: 50px !important }</style><p id=a>x</p><p id=b>y</p>)");
    Animator an;
    std::unique_ptr<StyledDocument> styles;
    const auto restyle = [&](double t) {
        auto next = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
        an.styled(*next, styles.get(), t);
        styles = std::move(next);
    };
    const auto a = [&] { return styles->styleOf(elementById(*doc, "a")); };
    restyle(0);
    EXPECT_FALSE(an.running());   // nothing moves as it's first shown
    setAttribute(elementById(*doc, "a"), "class", "on");
    setAttribute(elementById(*doc, "b"), "class", "wide");
    restyle(10);
    EXPECT_TRUE(an.running());
    EXPECT_FLOAT_EQ(a()->opacity, 1);
    EXPECT_EQ(a()->color, (Color{9, 9, 9, 255}));                                     // no time to take
    EXPECT_FLOAT_EQ(styles->styleOf(elementById(*doc, "b"))->width.px, 50);           // nothing between auto and a length
    an.tick(*styles, 10.5);
    EXPECT_FLOAT_EQ(a()->opacity, 0.5f);
    EXPECT_FLOAT_EQ(a()->width.px, 100);                                              // waiting
    restyle(10.5);                                                                    // kept, and still laid over
    EXPECT_FLOAT_EQ(a()->opacity, 0.5f);
    an.tick(*styles, 12);
    EXPECT_FLOAT_EQ(a()->opacity, 0);
    EXPECT_FLOAT_EQ(a()->width.px, 200);
    setAttribute(elementById(*doc, "a"), "class", "");
    restyle(12);                                                                      // back, from where it's got to
    an.tick(*styles, 12.5);
    EXPECT_FLOAT_EQ(a()->opacity, 0.5f);
    EXPECT_FLOAT_EQ(a()->width.px, 200);
    an.tick(*styles, 20);
    EXPECT_FALSE(an.running());
    EXPECT_FLOAT_EQ(a()->width.px, 100);
    int ends = 0;
    for (const Animator::Event& e : an.takeEvents()) ends += e.type == "transitionend";
    EXPECT_EQ(ends, 3);   // opacity's, opacity's back, width's back
}

// A transform's moves go through what's before them in the list, as a matrix product.
TEST(Transform, MovesThroughWhatComesBefore) {
    auto doc = parseHtml("<p id=a style='transform:scale(2) translate(10px,5px)'>a</p><p id=b style='transform:translate(10px) scale(2)'>b</p>"
                         "<p id=c style='transform:rotate(90deg) translateX(10px)'>c</p>");
    StyledDocument styles(*doc, css::MediaContext{800, 600});
    const auto by = [&](const char* id) { return styles.styleOf(elementById(*doc, id)); };
    EXPECT_FLOAT_EQ(by("a")->transform_shift[0].px, 20);
    EXPECT_FLOAT_EQ(by("a")->transform_shift[1].px, 10);
    EXPECT_FLOAT_EQ(by("b")->transform_shift[0].px, 10);
    EXPECT_NEAR(by("c")->transform_shift[0].px, 0, 1e-4);
    EXPECT_NEAR(by("c")->transform_shift[1].px, 10, 1e-4);   // turned onto y
}

TEST(Motion, KeyframesFillsDirectionsAndTurns) {
    auto doc = parseHtml(R"(<!doctype html><style>
        @keyframes fade { from { opacity: 0 } 50% { opacity: .8; animation-timing-function: linear } to { opacity: 1 } }
        @keyframes spin { to { transform: rotate(360deg) } } @keyframes slide { from { left: 0 } to { left: 100px } }
        #f { opacity: 0; animation: fade 2s linear 1s both } #s { animation: spin 4s linear infinite }
        #p { position: absolute; animation: slide 1s linear 2 alternate } #n { animation: nothing 1s; opacity: .3 }
        #q::before { content: 'x'; animation: fade 2s linear forwards }</style>
        <p id=f>f</p><p id=s>s</p><p id=p>p</p><p id=n>n</p><p id=q>q</p>)");
    Animator an;
    StyledDocument styles(*doc, css::MediaContext{800, 600});
    const auto by = [&](const char* id) { return styles.styleOf(elementById(*doc, id)); };
    an.styled(styles, nullptr, 100);
    EXPECT_FLOAT_EQ(by("f")->opacity, 0);
    EXPECT_FLOAT_EQ(by("n")->opacity, 0.3f);
    an.tick(styles, 102);      // 1 s in: half way
    EXPECT_NEAR(by("f")->opacity, 0.8f, 1e-4);
    EXPECT_NEAR(styles.beforeOf(elementById(*doc, "q"))->opacity, 1, 1e-4);
    EXPECT_NEAR(by("s")->transform_linear[0], -1, 1e-4);   // half a turn
    EXPECT_FALSE(an.finiteRunning() && !an.running());
    an.tick(styles, 100.25);
    EXPECT_NEAR(by("p")->offset[Left].px, 25, 1e-3);
    an.tick(styles, 101.25);   // on its way back
    EXPECT_NEAR(by("p")->offset[Left].px, 75, 1e-3);
    an.tick(styles, 110);
    EXPECT_TRUE(by("p")->offset[Left].is_auto);            // over, and not filling
    EXPECT_FLOAT_EQ(by("f")->opacity, 1);                  // filling
    EXPECT_TRUE(an.running());                             // the turning one
    EXPECT_FALSE(an.finiteRunning());
    int ended = 0;
    for (const Animator::Event& e : an.takeEvents()) ended += e.type == "animationend";
    EXPECT_EQ(ended, 3);
}

// A script's: over the rules' own, from when it says it began, and telling nothing.
TEST(Motion, WhatAScriptAnimates) {
    auto doc = parseHtml(R"(<!doctype html><style>p { opacity: .2; color: rgb(0, 0, 9) }</style><div><p id=a>a</p><p id=b>b</p></div>)");
    Node* a = const_cast<Node*>(elementById(*doc, "a"));
    const auto put = [&](uint32_t serial, bool paused) {
        auto m = std::make_shared<ScriptMotions>();
        ScriptMotions::One o;
        o.frames = css::parseStylesheet("@keyframes m{0%{opacity:0;left:0px;}100%{opacity:1;left:100px;}}").keyframes.at(0);
        o.spec.name = "m" + std::to_string(serial);
        o.spec.scripts = o.spec.fill_forwards = true;
        o.spec.easing.kind = Easing::Kind::Linear;
        o.spec.duration = 2;
        o.spec.began = 99;
        o.spec.paused = paused;
        o.spec.held = 0.5;
        m->list.push_back(std::move(o));
        a->makeRare().motions = std::move(m);
        a->motions_serial = serial;
    };
    put(1, false);
    Animator an;
    StyledDocument first(*doc, css::MediaContext{800, 600});
    an.styled(first, nullptr, 100);
    const auto of = [&](const StyledDocument& s, const char* id) { return s.styleOf(elementById(*doc, id)); };
    EXPECT_FLOAT_EQ(of(first, "a")->opacity, 0.5f);            // (a second in already)
    EXPECT_FLOAT_EQ(of(first, "a")->offset[Left].px, 50);
    EXPECT_FLOAT_EQ(of(first, "b")->opacity, 0.2f);            // its twin isn't moved
    EXPECT_TRUE(an.finiteRunning());
    an.tick(first, 200);
    EXPECT_FLOAT_EQ(of(first, "a")->opacity, 1);               // stays as it ended
    EXPECT_TRUE(an.takeEvents().empty());
    put(2, true);
    StyledDocument second(*doc, css::MediaContext{800, 600});
    an.styled(second, &first, 201);
    EXPECT_FLOAT_EQ(of(second, "a")->opacity, 0.25f);          // held half a second in
    an.tick(second, 205);
    EXPECT_FLOAT_EQ(of(second, "a")->opacity, 0.25f);
    a->makeRare().motions.reset(), a->motions_serial = 0;
    StyledDocument third(*doc, css::MediaContext{800, 600});
    an.styled(third, &second, 206);
    EXPECT_FLOAT_EQ(of(third, "a")->opacity, 0.2f);
    EXPECT_FALSE(an.running());
}

TEST(Motion, Easings) {
    const auto easing = [](const char* css) {
        Easing e;
        size_t i = 0;
        EXPECT_TRUE(easingAt(css::tokenize(css), i, e)) << css;
        return e;
    };
    EXPECT_FLOAT_EQ(easing("linear").at(0.3f), 0.3f);
    EXPECT_NEAR(easing("ease").at(0.5f), 0.8024f, 1e-3);
    EXPECT_NEAR(easing("ease-in-out").at(0.5f), 0.5f, 1e-3);
    EXPECT_FLOAT_EQ(easing("steps(4)").at(0.3f), 0.25f);
    EXPECT_FLOAT_EQ(easing("steps(4, start)").at(0.3f), 0.5f);
    EXPECT_FLOAT_EQ(easing("step-end").at(0.99f), 0);
    EXPECT_NEAR(easing("cubic-bezier(.5,-.5,.5,1.5)").at(0.5f), 0.5f, 1e-3);
}

// In shadow trees too, and of what's slotted: up the composed tree. Roots of the same
// sheets share their rules, each still with its own host.
TEST(Restyle, AChainGoesThroughShadowTrees) {
    auto doc = parseHtml(R"(<!doctype html><style>.r { color: rgb(9, 0, 0) } x-a { font-size: 20px } x-a::part(p) { font-weight: 700 }</style>
      <x-a class=r><template shadowrootmode=open><style>:host(.r) b { color: rgb(1, 0, 0) } ::slotted(u) { font-size: 2em } div { font-size: 2em }</style>
        <div><slot></slot></div><b part=p>b</b><slot name=none><s>f</s></slot></template><u id=u1>1</u><i id=i slot=nowhere>n</i></x-a>
      <x-a><template shadowrootmode=open><style>:host(.r) b { color: rgb(1, 0, 0) } ::slotted(u) { font-size: 2em } div { font-size: 2em }</style>
        <div><slot></slot></div><b part=p>b</b><slot name=none><s>f</s></slot></template><u id=u2>2</u></x-a>)");
    attachDeclarativeShadowRoots(*doc);
    const StyledDocument fresh(*doc, css::MediaContext{800, 600});
    std::vector<const Node*> asked, todo{doc->documentElement()};
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (n->isElement() && fresh.styleOf(n) && fresh.styleOf(n)->display != Display::None) asked.push_back(n);
        todo.insert(todo.end(), n->children.begin(), n->children.end());
        if (n->shadow_root) todo.push_back(n->shadow_root);
    }
    size_t in_shadow = 0;
    for (const Node* n : asked) {
        auto chain = StyledDocument::chainOf(n, *doc, css::MediaContext{800, 600}, {}, {}, nullptr, &fresh);
        ASSERT_TRUE(chain) << n->name;
        EXPECT_EQ(chain->styleOf(n)->color, fresh.styleOf(n)->color) << n->name;
        EXPECT_EQ(chain->styleOf(n)->font_size, fresh.styleOf(n)->font_size) << n->name;
        EXPECT_EQ(chain->styleOf(n)->font_weight, fresh.styleOf(n)->font_weight) << n->name;
        in_shadow += n->containingShadowRoot() != nullptr;
        if (n->name == "b") {
            EXPECT_EQ(fresh.styleOf(n)->font_weight, 700);
            EXPECT_EQ(fresh.styleOf(n)->color.r, n->containingShadowRoot()->shadow_host->attr("class") ? 1 : 0);
        }
        if (n->name == "u") EXPECT_FLOAT_EQ(fresh.styleOf(n)->font_size, 80);
    }
    EXPECT_GE(in_shadow, 10u);
    EXPECT_FALSE(StyledDocument::chainOf(elementById(*doc, "i"), *doc, css::MediaContext{800, 600}, {}, {}, nullptr, &fresh)->styleOf(elementById(*doc, "i")));   // in no slot
}

TEST(Restyle, AsksFontsOnlyForCh) {
    auto doc = parseHtml("<!doctype html><style>#a{width:10em}</style><p id=a>x</p>");
    const StyledDocument plain(*doc, css::MediaContext{800, 600});
    EXPECT_FALSE(plain.asksFonts());
    auto doc2 = parseHtml("<!doctype html><style>#a{width:10ch}</style><p id=a>x</p>");
    const StyledDocument ch(*doc2, css::MediaContext{800, 600});
    EXPECT_TRUE(ch.asksFonts());
    const StyledDocument kept(*doc2, css::MediaContext{800, 600}, {}, {}, nullptr, &ch);
    EXPECT_TRUE(kept.asksFonts());
}

// As Chrome computes them, to a unit.
TEST(Colors, SpacesAndMixes) {
    const auto near = [](const char* css, int r, int g, int b, int a) {
        Color c{1, 2, 3, 4};
        ASSERT_TRUE(parseColor(css::tokenize(css), Color{10, 20, 30, 255}, c)) << css;
        EXPECT_NEAR(c.r, r, 1) << css;
        EXPECT_NEAR(c.g, g, 1) << css;
        EXPECT_NEAR(c.b, b, 1) << css;
        EXPECT_NEAR(c.a, a, 1) << css;
    };
    near("color-mix(in srgb,#FFFFFF 80%,transparent)", 255, 255, 255, 204);
    near("color-mix(in srgb, red, blue)", 128, 0, 128, 255);
    near("color-mix(in srgb, 25% red, blue)", 64, 0, 191, 255);
    near("color-mix(in srgb, red 20%, blue 20%)", 128, 0, 128, 102);
    near("color-mix(in srgb, currentColor 50%, color-mix(in srgb, rgb(10 20 30), rgb(10 20 30)))", 10, 20, 30, 255);
    near("color-mix(in oklab, white, black)", 99, 99, 99, 255);
    near("color-mix(in hsl, red, lime)", 255, 255, 0, 255);
    near("oklch(0.628 0.2577 29.23)", 255, 0, 0, 255);
    near("oklch(62.8% 0.2577 29.23deg / 50%)", 255, 0, 0, 128);
    near("oklab(1 0 0)", 255, 255, 255, 255);
    near("lab(54.29 80.8 69.89)", 255, 0, 0, 255);
    near("hwb(120 0% 50%)", 0, 128, 0, 255);
    near("color(srgb 1 0.5 0 / .5)", 255, 128, 0, 128);
    near("color(display-p3 1 1 1)", 255, 255, 255, 255);
    Color c;
    for (const char* bad : {"color-mix(in nothing, red, blue)", "color-mix(red, blue)", "color-mix(in srgb, red 0%, blue 0%)", "oklch(1 2)", "color(srgb 1 1)", "oklch(from red l c h)"})
        EXPECT_FALSE(parseColor(css::tokenize(bad), Color{}, c)) << bad;
}

TEST(Motion, AMovingColourIsInherited) {
    auto doc = parseHtml(R"(<!doctype html><style>@keyframes c { from { color: rgb(0,0,0) } to { color: rgb(100,0,0) } }
        #a { animation: c 1s linear forwards } #own { color: rgb(0,0,9) } #q::before { content: 'x' }</style>
        <div id=a><p id=p><b id=b>b</b><i id=own>i</i></p><u id=q>u</u></div>)");
    Animator an;
    StyledDocument styles(*doc, css::MediaContext{800, 600});
    an.styled(styles, nullptr, 0);
    an.tick(styles, 0.5);
    const auto red = [&](const char* id) { return static_cast<int>(styles.styleOf(elementById(*doc, id))->color.r); };
    EXPECT_EQ(red("a"), 50);
    EXPECT_EQ(red("b"), 50);
    EXPECT_EQ(red("own"), 0);
    EXPECT_EQ(styles.beforeOf(elementById(*doc, "q"))->color.r, 50);
    an.tick(styles, 9);
    EXPECT_EQ(red("b"), 100);
}

TEST(Containers, QueriesAndUnits) {
    auto doc = parseHtml(R"(<!doctype html><style>
        #c { container: card / inline-size } #o { container-type: inline-size }
        @container (min-width: 300px) { p { color: rgb(1,0,0) } .n { & b { color: rgb(2,0,0) } } }
        @container other (min-width: 1px) { p { color: rgb(3,0,0) } }
        @container card (inline-size > 350px) { p { opacity: .5 } }
        @container style(--x) { p { opacity: .1 } }
        i { width: 50cqw }</style>
        <div id=o><div id=c><p id=p>x</p><div class=n><b id=b>b</b></div><i id=i>i</i></div></div><p id=out>y</p>)");
    css::ContainerSizes sizes;
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600, &sizes});
    EXPECT_EQ(styles->containers().size(), 2u);
    const auto by = [&](const char* id) { return styles->styleOf(elementById(*doc, id)); };
    EXPECT_EQ(by("p")->color.r, 0);               // not laid out yet
    const auto at = [&](float w) {
        sizes[elementById(*doc, "c")] = {w, 0};
        styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600, &sizes}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
    };
    at(320);
    EXPECT_EQ(by("p")->color.r, 1);
    EXPECT_EQ(by("b")->color.r, 2);
    EXPECT_FLOAT_EQ(by("p")->opacity, 1);
    EXPECT_FLOAT_EQ(by("i")->width.px, 160);
    EXPECT_EQ(by("out")->color.r, 0);
    at(400);
    EXPECT_FLOAT_EQ(by("p")->opacity, 0.5f);
    at(200);                                      // (kept styles don't stay behind)
    EXPECT_EQ(by("p")->color.r, 0);
    EXPECT_FLOAT_EQ(by("i")->width.px, 100);
}

TEST(CustomProperties, Registered) {
    auto doc = parseHtml(R"(<!doctype html><style>
        @property --w { syntax: "*"; inherits: false; initial-value: 7px }
        @property --i { syntax: "<length>"; inherits: true; initial-value: 3px }
        @property --bad { syntax: "<length>"; inherits: false }
        p { width: var(--w, 1px); height: var(--i); margin-left: var(--bad, 5px) } #set { --w: 9px; --i: 4px }
        </style><div id=set><p id=in>x</p></div><p id=out style="--w: 2px">y</p><p id=plain>z</p>)");
    const StyledDocument styles(*doc, css::MediaContext{800, 600});
    const auto by = [&](const char* id) { return styles.styleOf(elementById(*doc, id)); };
    EXPECT_FLOAT_EQ(by("in")->width.px, 7);      // not inherited; its initial value before the fallback
    EXPECT_FLOAT_EQ(by("in")->height.px, 4);
    EXPECT_FLOAT_EQ(by("out")->width.px, 2);
    EXPECT_FLOAT_EQ(by("plain")->height.px, 3);
    EXPECT_FLOAT_EQ(by("plain")->margin[3].px, 5);
}

// Classes, other attributes and text changed at random, styled again with only those
// (and their later siblings where a selector looks back): as styling it all gives.
TEST(Restyle, AttributesOnly) {
    uint32_t seed = std::getenv("FUZZ_SEED") ? static_cast<uint32_t>(std::atoi(std::getenv("FUZZ_SEED"))) : 77;
    const int rounds = std::getenv("FUZZ_ROUNDS") ? std::atoi(std::getenv("FUZZ_ROUNDS")) : 40;
    const auto rnd = [&seed](uint32_t n) {
        seed = seed * 1664525 + 1013904223;
        return (seed >> 8) % n;
    };
    static const char* const kClasses[] = {"", "a", "b", "a b", "on", "b on"};
    static const char* const kData[] = {"", "1", "2", "x y"};
    static const char* const kText[] = {"", "t", "hello"};
    size_t parts = 0;
    for (int round = 0; round < rounds; ++round) {
        const bool siblings = round % 2 == 1, has = round % 3 == 1, loose_has = round % 9 == 7;
        std::string css = "p{padding-left:1px} .a .b{font-weight:700} .on{color:red} .a>.b{width:9px} [data-k='1']{opacity:.5} [data-k] u{font-size:30px}"
                          " .b:empty{margin-top:4px} :not(.a)>i{width:3px} p:first-child{width:5em} [hidden]{display:none} .on b{display:none}";
        if (siblings) css += " .on + b{color:blue} .a ~ i{margin-top:7px} :nth-child(2 of .b){width:11px} :is(.on ~ span) u{opacity:.25}";
        if (has) css += " div:has(> .on) i{opacity:.3} .a:has(.on) u{font-size:20px} b:has(i.b){display:none}";
        // (Half of them with one that looks aside too: then all under the anchor's parent counts.)
        if (has && round % 2 == 0) css += " p:has(+ .on){width:13px} span:has(~ .b) + i{margin-top:2px}";
        if (loose_has) css += " :has(> .b) > p{opacity:.75}";
        auto doc = parseHtml("<!doctype html><style>" + css + "</style><div id=r></div>");
        std::vector<Node*> all{const_cast<Node*>(elementById(*doc, "r"))};
        std::vector<Node*> texts;
        for (int i = 0; i < 40; ++i) {
            static const char* const kTags[] = {"div", "p", "b", "i", "u", "span"};
            Node* n = doc->make(NodeType::Element);
            n->name = kTags[rnd(6)];
            n->ns = Namespace::Html;
            if (rnd(2) == 0) n->attrs.push_back({"class", kClasses[rnd(std::size(kClasses))]});
            if (rnd(4) == 0) n->attrs.push_back({"data-k", kData[rnd(std::size(kData))]});
            all[rnd(static_cast<uint32_t>(all.size()))]->insertBefore(n, nullptr);
            all.push_back(n);
            if (rnd(4) == 0) {
                Node* t = doc->make(NodeType::Text);
                t->data = kText[rnd(std::size(kText))];
                n->insertBefore(t, nullptr);
                texts.push_back(t);
            }
        }
        auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
        for (int step = 0; step < 20; ++step) {
            std::vector<const Node*> changed;
            const uint32_t how_many = 1 + rnd(3);
            for (uint32_t k = 0; k < how_many; ++k) {
                Node* n = all[1 + rnd(static_cast<uint32_t>(all.size() - 1))];
                switch (rnd(5)) {
                    case 4: {
                        // Taken out, and maybe put in somewhere else (not inside itself).
                        Node* from = n->parent;
                        if (!from) continue;
                        from->remove(n);
                        changed.push_back(from);
                        changed.push_back(n);   // (as the page's script notes a removal)
                        if (rnd(3)) {
                            Node* to = all[rnd(static_cast<uint32_t>(all.size()))];
                            bool inside = false;
                            for (Node* p = to; p; p = p->parent) inside = inside || p == n;
                            if (!inside && to->isElement()) {
                                to->insertBefore(n, to->children.empty() || rnd(2) ? nullptr : to->children[rnd(static_cast<uint32_t>(to->children.size()))]);
                                changed.push_back(to);
                                continue;
                            }
                        }
                        break;   // (n itself: out)
                    }
                    case 0: setAttribute(n, "class", kClasses[rnd(std::size(kClasses))]); break;
                    case 1: setAttribute(n, "data-k", kData[rnd(std::size(kData))]); break;
                    case 2:
                        if (rnd(4) == 0) setAttribute(n, "hidden", "");
                        else n->attrs.erase(std::remove_if(n->attrs.begin(), n->attrs.end(), [](const Attribute& a) { return a.name == "hidden"; }), n->attrs.end());
                        break;
                    default:
                        if (texts.empty()) continue;
                        Node* t = texts[rnd(static_cast<uint32_t>(texts.size()))];
                        t->data = kText[rnd(std::size(kText))];
                        n = t->parent;
                        break;
                }
                changed.push_back(n);
            }
            // (TEST_FULL_RESTYLE=1: all of it styled again with the last styles, not just those.)
            auto next = std::getenv("TEST_FULL_RESTYLE") ? nullptr : StyledDocument::withStyleAttributes({}, changed, *doc, css::MediaContext{800, 600}, {}, {}, nullptr, *styles);
            const bool partial = next != nullptr;
            if (next) ++parts;
            else next = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
            const StyledDocument fresh(*doc, css::MediaContext{800, 600});
            for (const Node* n : all) {
                const ComputedStyle *a = next->styleOf(n), *b = fresh.styleOf(n);
                ASSERT_EQ(a != nullptr, b != nullptr) << round << " " << step << " " << n->name << " partial " << partial;
                if (!a) continue;
                ASSERT_EQ(a->color, b->color) << round << " " << step << " " << n->name << " partial " << partial;
                ASSERT_EQ(a->display, b->display) << round << " " << step << " " << n->name << " partial " << partial;
                ASSERT_FLOAT_EQ(a->font_size, b->font_size) << round << " " << step << " " << n->name << " partial " << partial;
                ASSERT_FLOAT_EQ(a->width.px, b->width.px) << round << " " << step << " " << n->name << " partial " << partial;
                ASSERT_FLOAT_EQ(a->margin[0].px, b->margin[0].px) << round << " " << step << " " << n->name << " partial " << partial;
                ASSERT_FLOAT_EQ(a->opacity, b->opacity) << round << " " << step << " " << n->name << " partial " << partial;
                ASSERT_EQ(a->font_weight, b->font_weight) << round << " " << step << " " << n->name << " partial " << partial;
            }
            styles = std::move(next);
        }
    }
    EXPECT_GT(parts, static_cast<size_t>(rounds) * 10);
}

// A page with shadow trees is restyled in part where a change is away from them (daum.net's
// web components had all its 3000 elements styled again at each of its carousels' steps);
// a change in one, to a host, or to what's slotted into one styles the whole page, and
// either way the styles are as the whole page styled afresh has them.
TEST(Restyle, BesideShadowTrees) {
    uint32_t seed = 91;
    const auto rnd = [&seed](uint32_t n) {
        seed = seed * 1664525 + 1013904223;
        return (seed >> 8) % n;
    };
    auto doc = parseHtml(R"(<!doctype html><style>
        .on { color: rgb(200, 0, 0) } .a .b { font-weight: 700 } .on + p { width: 9px }
        x-card.on { font-size: 30px } x-card::part(t) { opacity: .5 } x-card .on { margin-top: 3px }
      </style>
      <div id=light><p class=a>1<b>2</b></p><p>3</p><span class=b>4</span><div><i>5</i><u>6</u></div></div>
      <x-card id=h1><template shadowrootmode=open><style>
          :host { width: 50px } :host(.on) b { font-size: 21px } ::slotted(.on) { opacity: .25 }
          .in { color: rgb(0, 0, 200) } b.on { margin-top: 8px }
        </style><b part=t>t</b><i class=in>i</i><slot></slot></template><em>slotted</em><strong>too</strong></x-card>
      <div id=more><x-card id=h2><template shadowrootmode=open><style>:host { display: block } u.on { width: 7px }</style><u>u</u><slot></slot></template><q>q</q></x-card></div>)");
    attachDeclarativeShadowRoots(*doc);
    std::vector<Node*> light, near;   // away from the shadow trees; and in, on or slotted into one
    std::vector<Node*> todo{doc->root()};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (n->shadow_root) todo.push_back(n->shadow_root);
        for (Node* c : n->children) todo.push_back(c);
        if (!n->isElement() || n->name == "style" || n->name == "slot" || n->name == "template") continue;
        bool by_shadow = n->containingShadowRoot() != nullptr;
        for (const Node* p = n; p && !by_shadow; p = p->parent) by_shadow = p->shadow_root != nullptr;
        for (const Node* c = n; c && !by_shadow; c = nullptr)
            for (const Node* d : c->children) by_shadow = by_shadow || d->shadow_root != nullptr;
        // (Nor #light: a sibling rule has the hosts after it styled with it. Nor what's
        // around the hosts.)
        const std::string* id = n->attr("id");
        if (n->name == "html" || n->name == "body" || n->name == "head" || (id && (*id == "more" || *id == "light"))) continue;
        (by_shadow ? near : light).push_back(n);
    }
    ASSERT_GE(light.size(), 6u);
    ASSERT_GE(near.size(), 8u);
    static const char* const kClasses[] = {"", "on", "a", "b", "a on"};
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    ASSERT_TRUE(styles->hasShadowTrees());
    size_t parts = 0, light_steps = 0;
    for (int step = 0; step < 120; ++step) {
        const bool away = rnd(3) != 0;
        Node* n = away ? light[rnd(static_cast<uint32_t>(light.size()))] : near[rnd(static_cast<uint32_t>(near.size()))];
        setAttribute(n, "class", kClasses[rnd(std::size(kClasses))]);
        auto next = StyledDocument::withStyleAttributes({}, {n}, *doc, css::MediaContext{800, 600}, {}, {}, nullptr, *styles);
        const std::string what = std::to_string(step) + " " + n->name + (away ? " away" : " near");
        if (away) ++light_steps;
        if (next) ++parts;
        else {
            EXPECT_FALSE(away) << what << ": not styled in part";
            next = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
        }
        EXPECT_TRUE(next->hasShadowTrees()) << what;
        // (Into the shadow trees too, and what the rules above set.)
        const StyledDocument fresh(*doc, css::MediaContext{800, 600});
        std::vector<const Node*> walk{doc->root()};
        while (!walk.empty()) {
            const Node* e = walk.back();
            walk.pop_back();
            if (e->shadow_root) walk.push_back(e->shadow_root);
            walk.insert(walk.end(), e->children.begin(), e->children.end());
            if (!e->isElement()) continue;
            const ComputedStyle *a = next->styleOf(e), *b = fresh.styleOf(e);
            ASSERT_EQ(a == nullptr, b == nullptr) << what << " <" << e->name << ">";
            if (!a) continue;
            EXPECT_EQ(a->color, b->color) << what << " <" << e->name << ">";
            EXPECT_EQ(a->display, b->display) << what << " <" << e->name << ">";
            EXPECT_FLOAT_EQ(a->font_size, b->font_size) << what << " <" << e->name << ">";
            EXPECT_EQ(a->font_weight, b->font_weight) << what << " <" << e->name << ">";
            EXPECT_FLOAT_EQ(a->width.px, b->width.px) << what << " <" << e->name << ">";
            EXPECT_FLOAT_EQ(a->margin[0].px, b->margin[0].px) << what << " <" << e->name << ">";
            EXPECT_FLOAT_EQ(a->opacity, b->opacity) << what << " <" << e->name << ">";
        }
        if (HasFailure()) return;
        styles = std::move(next);
    }
    EXPECT_EQ(parts, light_steps);
    EXPECT_GT(light_steps, 50u);
}

// Keyframes put in on a page with shadow trees: what's in those trees (and slotted into
// them), whose rules may name them, is styled again; the rest of the page is kept
// (daum.net's web components had each script's spinner restyle all 1800 elements).
TEST(Restyle, KeyframesWithShadowTreesKeepTheRest) {
    auto doc = parseHtml(R"(<!doctype html><style id=s>p{color:red}</style><div id=d><p id=q>y</p></div>
      <x-card id=host><template shadowrootmode=open><style>i{animation:spin 1s} ::slotted(u){animation:spin 1s}</style><i>x</i><slot></slot></template><u id=lu>1</u></x-card>)");
    attachDeclarativeShadowRoots(*doc);
    Node* const sheet = elementById(*doc, "s");
    const Node* host = elementById(*doc, "host");
    ASSERT_TRUE(host && host->shadow_root);
    const Node* inner = nullptr;
    for (const Node* c : host->shadow_root->children)
        if (c->isHtml("i")) inner = c;
    ASSERT_TRUE(inner);
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    EXPECT_FALSE(styles->styleOf(inner)->animations);
    const ComputedStyle* q = styles->styleOf(elementById(*doc, "q"));
    sheet->makeRare().adopted_css.push_back(std::make_shared<const std::string>("@keyframes spin{to{opacity:0}}"));
    styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
    expectSameAsFresh(*doc, *styles, "keyframes with shadow trees");
    const StyledDocument fresh(*doc, css::MediaContext{800, 600});
    ASSERT_TRUE(fresh.styleOf(inner)->animations);
    ASSERT_TRUE(styles->styleOf(inner)->animations);
    EXPECT_TRUE(styles->styleOf(elementById(*doc, "lu"))->animations);
    EXPECT_EQ(styles->styleOf(elementById(*doc, "q")), q);   // kept, the very one
    sheet->makeRare().adopted_css.pop_back();
    styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
    EXPECT_FALSE(styles->styleOf(inner)->animations);
    EXPECT_FALSE(styles->styleOf(elementById(*doc, "lu"))->animations);
}

// A data- attribute no selector asks about changes no style: everything's kept (one on
// <html> restyled all of github.com). One a selector asks about isn't ignored.
TEST(Restyle, UnaskedDataAttributesKeepStyles) {
    auto doc = parseHtml("<!doctype html><style>[data-on] p{color:red} p{width:5ch}</style><div id=d><p id=p>x</p><p>y</p></div>");
    StyledDocument first(*doc, css::MediaContext{800, 600});
    Node* root = const_cast<Node*>(doc->documentElement());
    setAttribute(root, "data-turbo-loaded", "");
    StyledDocument second(*doc, css::MediaContext{800, 600}, {}, {}, nullptr, &first);
    EXPECT_TRUE(second.allKept());
    setAttribute(const_cast<Node*>(elementById(*doc, "d")), "data-on", "");
    StyledDocument third(*doc, css::MediaContext{800, 600}, {}, {}, nullptr, &second);
    EXPECT_FALSE(third.allKept());
    EXPECT_EQ(third.styleOf(elementById(*doc, "p"))->color, (Color{255, 0, 0, 255}));
    // Fonts come: only what was measured from one (ch) is styled again.
    StyledDocument fourth(*doc, css::MediaContext{800, 600, nullptr, 1}, {}, {}, nullptr, &third);
    EXPECT_NE(fourth.styleOf(elementById(*doc, "p")), third.styleOf(elementById(*doc, "p")));
    EXPECT_EQ(fourth.styleOf(elementById(*doc, "d")), third.styleOf(elementById(*doc, "d")));
}

// Rules put in and taken out (a script's insertRule): only what they could be about is
// styled again, and it all comes out as styling it all gives.
TEST(Restyle, RulesPutInAndTakenOut) {
    auto doc = parseHtml("<!doctype html><style id=s>p{color:red}</style><div id=d class=a><p id=p class=b>x</p></div><div id=e><p id=q>y</p></div>");
    Node* const sheet = elementById(*doc, "s");
    const auto rule = [](const char* css) { return std::make_shared<const std::string>(css); };
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const ComputedStyle* q = styles->styleOf(elementById(*doc, "q"));
    const auto again = [&](const char* step) {
        styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
        expectSameAsFresh(*doc, *styles, step);
    };
    sheet->makeRare().adopted_css.push_back(rule(".nothing{color:blue}"));
    again("of nothing there");
    EXPECT_TRUE(styles->allKept());
    sheet->makeRare().adopted_css.push_back(rule(".a{font-size:40px}"));
    again("of the first div");
    EXPECT_FALSE(styles->allKept());
    EXPECT_EQ(styles->styleOf(elementById(*doc, "p"))->font_size, 40);
    EXPECT_EQ(styles->styleOf(elementById(*doc, "q")), q);   // kept, the very one
    sheet->makeRare().adopted_css.pop_back();
    again("taken out");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "q")), q);
    // A spinner's rules: its keyframes, and one with nothing to tell its element itself by.
    sheet->makeRare().adopted_css.push_back(rule("@keyframes turn{to{rotate:1turn}} .wait{animation:turn 1s} .wait>:first-child{color:blue} .a>:first-child{color:blue}"));
    again("a spinner's");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "q")), q);
    EXPECT_EQ(styles->styleOf(elementById(*doc, "p"))->color.b, 0xFF);
    // Keyframes a rule there already names.
    sheet->makeRare().adopted_css.push_back(rule(".a{animation:later 1s}"));
    again("an animation of keyframes not there");
    EXPECT_FALSE(styles->styleOf(elementById(*doc, "d"))->animations);
    sheet->makeRare().adopted_css.push_back(rule("@keyframes later{to{opacity:0}}"));
    again("the keyframes");
    EXPECT_TRUE(styles->styleOf(elementById(*doc, "d"))->animations);
    EXPECT_EQ(styles->styleOf(elementById(*doc, "q")), q);
    sheet->makeRare().adopted_css.pop_back();
    again("and not");
    EXPECT_FALSE(styles->styleOf(elementById(*doc, "d"))->animations);
    sheet->makeRare().adopted_css.push_back(rule("*{color:blue}"));
    again("of everything");
    EXPECT_NE(styles->styleOf(elementById(*doc, "q")), q);

    uint32_t seed = std::getenv("FUZZ_SEED") ? static_cast<uint32_t>(std::atoi(std::getenv("FUZZ_SEED"))) : 7;
    const int rounds = std::getenv("FUZZ_ROUNDS") ? std::atoi(std::getenv("FUZZ_ROUNDS")) : 30;
    const auto rnd = [&seed](uint32_t n) {
        seed = seed * 1664525 + 1013904223;
        return (seed >> 8) % n;
    };
    const std::string classes[] = {"a", "b", "c", "d"}, tags[] = {"div", "p", "span"};
    const auto simple = [&]() -> std::string {
        switch (rnd(11)) {
            case 0: return tags[rnd(3)];
            case 1: return "#n" + std::to_string(rnd(40));
            case 2: return "[data-x]";
            case 3: return "[data-x=\"" + std::to_string(rnd(2)) + "\"]";
            case 4: return "." + classes[rnd(4)] + "." + classes[rnd(4)];
            case 5: return tags[rnd(3)] + ":has(." + classes[rnd(4)] + ")";
            case 6: return "." + classes[rnd(4)] + ":not(." + classes[rnd(4)] + ")";
            case 7: return "." + classes[rnd(4)] + (rnd(2) ? ":first-child" : ":last-child");
            case 8: return rnd(2) ? ":first-child" : ":not(." + classes[rnd(4)] + ")";
            default: return "." + classes[rnd(4)];
        }
    };
    const auto made = [&] {
        std::string css = simple();
        for (uint32_t n = rnd(3); n; --n) css += std::string(rnd(2) ? " " : rnd(2) ? ">" : rnd(2) ? "+" : "~") + simple();
        if (rnd(12) == 0) css = "*";
        if (rnd(6) == 0) return std::make_shared<const std::string>("@keyframes " + std::string(rnd(2) ? "f1" : "f2") + "{to{opacity:." + std::to_string(rnd(9)) + "}}" + (rnd(2) ? css + "{color:red}" : ""));
        if (rnd(5) == 0) css += std::string("{animation:") + (rnd(3) ? (rnd(2) ? "f1" : "f2") : "var(--n)") + " 1s;--n:f1}." + classes[rnd(4)];
        css += "{" + (rnd(3) ? "color:rgb(" + std::to_string(rnd(200)) + ",0,0)" : rnd(2) ? "font-size:" + std::to_string(rnd(40) + 5) + "px" : std::string(rnd(2) ? "font-size:inherit" : "display:none")) + "}";
        if (rnd(8) == 0) css = std::string("@media (min-width:") + (rnd(2) ? "100px" : "2000px") + "){" + css + "}";
        return std::make_shared<const std::string>(css);
    };
    for (int r = 0; r < rounds; ++r) {
        std::string html = "<!doctype html><style id=s>.a{color:green}</style><style id=t></style>";
        for (int i = 0; i < 40; ++i) html += "<" + tags[rnd(3)] + " id=n" + std::to_string(i) + " class='" + classes[rnd(4)] + " " + classes[rnd(4)] + "'>" + (rnd(2) ? "</div></p></span>" : "");
        doc = parseHtml(html);
        styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
        for (int k = 0; k < 40; ++k) {
            auto& css = elementById(*doc, rnd(2) ? "s" : "t")->makeRare().adopted_css;
            Node* const n = elementById(*doc, "n" + std::to_string(rnd(40)));
            switch (rnd(6)) {
                case 0: case 1: css.insert(css.begin() + rnd(static_cast<uint32_t>(css.size()) + 1), made()); break;
                case 2: if (!css.empty()) css.erase(css.begin() + rnd(static_cast<uint32_t>(css.size()))); break;
                case 3: if (css.size() > 1) std::swap(css[0], css[rnd(static_cast<uint32_t>(css.size()))]); break;
                case 4: if (n) setAttribute(n, "class", classes[rnd(4)] + " " + classes[rnd(4)]); break;
                default: if (n) setAttribute(n, rnd(2) ? "data-x" : "style", rnd(2) ? "1" : rnd(2) ? "font-size:9px" : "animation:f2 1s"); break;
            }
            again("at random");
            if (::testing::Test::HasFailure()) return;
        }
    }
}

// A class put on that a :has() asks for, with a sheet put in at once: what the :has()
// is about styled again too.
TEST(Restyle, SheetsInPartWithHas) {
    auto doc = parseHtml("<!doctype html><style id=s></style><body><span id=a><li id=b><span id=c class=a><p></p></span></li><p id=e class=b></p></span><span id=z class=d></span>");
    Node* const sheet = elementById(*doc, "s");
    sheet->makeRare().adopted_css.push_back(std::make_shared<const std::string>("@media (min-width:100px){span:has(.d)>li{color:rgb(116,0,0)}}"));
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    EXPECT_EQ(styles->styleOf(elementById(*doc, "b"))->color.r, 0);
    setAttribute(elementById(*doc, "c"), "class", "a d");
    sheet->makeRare().adopted_css.push_back(std::make_shared<const std::string>("li .d #z{color:rgb(137,0,0)}"));
    auto part = StyledDocument::withSheets({}, {elementById(*doc, "c")}, *doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                           StyledDocument::ChMeasure{}, nullptr, *styles);
    if (part) styles = std::move(part);
    else styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
    expectSameAsFresh(*doc, *styles, "with :has()");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "b"))->color.r, 116);
}

// Sheets put in and taken out (adopted, and <style> elements), with elements changed
// meanwhile, styled again with only what changed (withSheets: the elements the rules could
// be about, matched): as styling it all gives.
TEST(Restyle, SheetsInPart) {
    uint32_t seed = std::getenv("FUZZ_SEED") ? static_cast<uint32_t>(std::atoi(std::getenv("FUZZ_SEED"))) : 17;
    const int rounds = std::getenv("FUZZ_ROUNDS") ? std::atoi(std::getenv("FUZZ_ROUNDS")) : 30;
    const auto rnd = [&seed](uint32_t n) {
        seed = seed * 1664525 + 1013904223;
        return (seed >> 8) % n;
    };
    const std::string classes[] = {"a", "b", "c", "d"}, tags[] = {"div", "p", "span", "li"};
    const auto simple = [&]() -> std::string {
        switch (rnd(12)) {
            case 0: return tags[rnd(4)];
            case 1: return "#n" + std::to_string(rnd(40));
            case 2: return "[data-x]";
            case 3: return "[data-x=\"" + std::to_string(rnd(2)) + "\"]";
            case 4: return "." + classes[rnd(4)] + "." + classes[rnd(4)];
            case 5: return tags[rnd(4)] + ":has(." + classes[rnd(4)] + ")";
            case 6: return "." + classes[rnd(4)] + ":not(." + classes[rnd(4)] + ")";
            case 7: return "." + classes[rnd(4)] + (rnd(2) ? ":first-child" : ":last-child");
            case 8: return rnd(2) ? ":first-child" : ":not(." + classes[rnd(4)] + ")";
            case 9: return "li" + std::string(rnd(2) ? ".a" : "");
            default: return "." + classes[rnd(4)];
        }
    };
    const auto made = [&] {
        std::string css = simple();
        for (uint32_t n = rnd(3); n; --n) css += std::string(rnd(2) ? " " : rnd(2) ? ">" : rnd(2) ? "+" : "~") + simple();
        if (rnd(14) == 0) css = "*";
        if (rnd(7) == 0) return "@keyframes " + std::string(rnd(2) ? "f1" : "f2") + "{to{opacity:." + std::to_string(rnd(9)) + "}}" + (rnd(2) ? css + "{color:red}" : "");
        if (rnd(6) == 0) css += std::string("{animation:") + (rnd(2) ? "f1" : "f2") + " 1s}." + classes[rnd(4)];
        if (rnd(9) == 0) css += "::before{content:'x';color:blue}." + classes[rnd(4)];
        css += "{" + (rnd(3) ? "color:rgb(" + std::to_string(rnd(200)) + ",0,0)" : rnd(2) ? "font-size:" + std::to_string(rnd(40) + 5) + "px" : std::string(rnd(2) ? "font-size:inherit" : "display:none")) + "}";
        if (rnd(8) == 0) css = std::string("@media (min-width:") + (rnd(2) ? "100px" : "2000px") + "){" + css + "}";
        return css;
    };
    size_t in_part = 0, steps = 0;
    for (int r = 0; r < rounds; ++r) {
        std::string html = "<!doctype html><style id=s>.a{color:green}</style><style id=t></style><body id=body>";
        for (int i = 0; i < 40; ++i) html += "<" + tags[rnd(4)] + " id=n" + std::to_string(i) + " class='" + classes[rnd(4)] + " " + classes[rnd(4)] + "'>" + (rnd(2) ? "</div></p></span></li>" : "");
        auto doc = parseHtml(html);
        auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
        std::vector<Node*> sheets;   // <style>s put in
        for (int k = 0; k < 30; ++k) {
            std::vector<const Node*> style_attributes, attributes;
            // Some elements changed, as a script's would be, then the sheets.
            for (uint32_t c = rnd(3); c; --c) {
                Node* const n = elementById(*doc, "n" + std::to_string(rnd(40)));
                if (!n) continue;
                if (rnd(3) == 0) {
                    setAttribute(n, "style", rnd(2) ? "font-size:9px" : "color:blue");
                    style_attributes.push_back(n);
                    if (std::getenv("FUZZ_TRACE")) std::fprintf(stderr, "step %d style attr of %s\n", k, n->attr("id")->c_str());
                } else {
                    setAttribute(n, rnd(2) ? "class" : "data-x", rnd(2) ? classes[rnd(4)] + " " + classes[rnd(4)] : "1");
                    attributes.push_back(n);
                    if (std::getenv("FUZZ_TRACE")) std::fprintf(stderr, "step %d attr of %s\n", k, n->attr("id")->c_str());
                }
            }
            switch (rnd(5)) {
                case 0: case 1: {
                    auto& css = elementById(*doc, rnd(2) ? "s" : "t")->makeRare().adopted_css;
                    const auto at = css.begin() + rnd(static_cast<uint32_t>(css.size()) + 1);
                    const std::string text = made();
                    if (std::getenv("FUZZ_TRACE")) std::fprintf(stderr, "step %d adopt %s\n", k, text.c_str());
                    css.insert(at, std::make_shared<const std::string>(text));
                    break;
                }
                case 2: {
                    auto& css = elementById(*doc, rnd(2) ? "s" : "t")->makeRare().adopted_css;
                    if (!css.empty()) {
                        const auto at = css.begin() + rnd(static_cast<uint32_t>(css.size()));
                        if (std::getenv("FUZZ_TRACE")) std::fprintf(stderr, "step %d unadopt %s\n", k, (*at)->c_str());
                        css.erase(at);
                    }
                    break;
                }
                case 3: {   // a <style> put in somewhere
                    Node* const parent = rnd(2) ? elementById(*doc, "body") : elementById(*doc, "n" + std::to_string(rnd(40)));
                    if (!parent) break;
                    Node* st = doc->make(NodeType::Element);
                    st->name = "style";
                    st->ns = Namespace::Html;
                    Node* t = doc->make(NodeType::Text);
                    t->data = made();
                    if (std::getenv("FUZZ_TRACE")) std::fprintf(stderr, "step %d style in %s: %s\n", k, parent->name.c_str(), t->data.c_str());
                    st->insertBefore(t, nullptr);
                    parent->insertBefore(st, parent->children.empty() || rnd(2) ? nullptr : parent->children[0]);
                    sheets.push_back(st);
                    attributes.push_back(parent);
                    break;
                }
                default: {   // and taken out
                    if (sheets.empty()) break;
                    const size_t i = rnd(static_cast<uint32_t>(sheets.size()));
                    Node* st = sheets[i];
                    sheets.erase(sheets.begin() + static_cast<ptrdiff_t>(i));
                    Node* parent = st->parent;
                    if (std::getenv("FUZZ_TRACE")) std::fprintf(stderr, "step %d style out of %s: %s\n", k, parent->name.c_str(), st->children[0]->data.c_str());
                    parent->remove(st);
                    attributes.push_back(parent);
                    attributes.push_back(st);
                    break;
                }
            }
            ++steps;
            auto part = StyledDocument::withSheets(style_attributes, attributes, *doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                  StyledDocument::ChMeasure{}, nullptr, *styles);
            if (part) {
                ++in_part;
                styles = std::move(part);
            } else {
                styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
            }
            expectSameAsFresh(*doc, *styles, "sheets in part");
            if (::testing::Test::HasFailure()) {
                std::fprintf(stderr, "round %d step %d\n", r, k);
                if (std::getenv("FUZZ_TRACE")) {
                    const std::function<void(const Node*, int)> dump = [&](const Node* n, int d) {
                        if (n->isElement()) {
                            const std::string* id = n->attr("id"); const std::string* c = n->attr("class"); const std::string* x = n->attr("data-x");
                            std::fprintf(stderr, "%*s<%s%s%s%s%s%s%s>\n", d * 2, "", n->name.c_str(), id ? " #" : "", id ? id->c_str() : "", c ? " ." : "", c ? c->c_str() : "", x ? " x=" : "", x ? x->c_str() : "");
                        }
                        for (const Node* ch : n->children) dump(ch, d + 1);
                    };
                    dump(elementById(*doc, "body"), 0);
                }
                return;
            }
        }
    }
    EXPECT_GT(in_part, steps / 3);   // (most of them, not all falling back)
}

// Styled again 120 times, only the last kept each time: the storage of the oldest styles is
// let go now and then (what's still kept from it copied), styles as styling it all gives,
// and the storage held stays bounded (under ASan: nothing's style in what was let go).
TEST(Restyle, ManyGenerations) {
    std::string html = "<!doctype html><style>.a{color:rgb(9,0,0)} .a p{font-size:20px} p:first-child::before{content:'x'}"
                       " .b{display:none}</style><body id=body>";
    for (int i = 0; i < 40; ++i) html += "<div id=d" + std::to_string(i) + "><p>t</p><p>u</p></div>";
    auto doc = parseHtml(html);
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    uint32_t seed = 7;
    size_t parts = 0, most = 0;
    for (int k = 0; k < 120; ++k) {
        seed = seed * 1664525 + 1013904223;
        Node* d = elementById(*doc, ("d" + std::to_string((seed >> 8) % 40)).c_str());
        setAttribute(d, "class", (seed >> 20) % 3 == 0 ? "b" : (seed >> 20) % 3 == 1 ? "a" : "");
        auto made = k % 17 == 16 ? nullptr
                                  : StyledDocument::withStyleAttributes({}, {d}, *doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                                        StyledDocument::ChMeasure{}, nullptr, *styles);
        if (made) ++parts;
        else made = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
        styles = std::move(made);   // (the one before, and what only it held, gone)
        most = std::max(most, styles->keepAlive().size());
        expectSameAsFresh(*doc, *styles, "generations");
        if (::testing::Test::HasFailure()) {
            std::fprintf(stderr, "step %d\n", k);
            return;
        }
    }
    EXPECT_GT(parts, 100u);
    EXPECT_LE(most, 33u);
}

// Styled again in part for a change elsewhere, a container grown meanwhile: what's in it
// is styled for its new size (the container itself kept, what's in it isn't).
TEST(Restyle, ContainerGrownInPart) {
    auto doc = parseHtml("<!doctype html><style>#c{container-type:inline-size} @container (min-width:300px){p{color:rgb(9,0,0)}}"
                         "</style><body id=body><div id=c><p id=p>x</p></div><span id=s></span></body>");
    css::ContainerSizes sizes;
    sizes[elementById(*doc, "c")] = {200, 0};
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600, &sizes});
    ASSERT_EQ(styles->styleOf(elementById(*doc, "p"))->color.r, 0);
    css::ContainerSizes grown = sizes;
    grown[elementById(*doc, "c")] = {400, 0};
    Node* body = elementById(*doc, "body");
    Node* e = doc->make(NodeType::Element);
    e->name = "em";
    e->ns = Namespace::Html;
    body->insertBefore(e, nullptr);
    auto made = StyledDocument::withStyleAttributes({}, {body}, *doc, css::MediaContext{800, 600, &grown}, StyledDocument::SheetLoader{},
                                                    StyledDocument::ChMeasure{}, nullptr, *styles);
    ASSERT_TRUE(made);
    EXPECT_EQ(made->styleOf(elementById(*doc, "p"))->color.r, 9);
}

// What's kept of a sibling selector's elements when others are put in among them: an
// element nothing looks at, put between `.a` and the `p` after it, stops `.a + p`; one put
// before them changes nothing of the `p` (nor of a :first-child's after the first).
TEST(Restyle, SiblingPutInBetween) {
    auto doc = parseHtml("<!doctype html><style>.a + p{color:rgb(200,0,0)} .a ~ i{color:rgb(0,200,0)} b:first-child{font-size:30px}"
                         "</style><body id=body><b id=f></b><div class=a id=a></div><p id=t></p><u id=u></u><i id=i></i></body>");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    ASSERT_EQ(styles->styleOf(elementById(*doc, "t"))->color.r, 200);
    const ComputedStyle* t_before = styles->styleOf(elementById(*doc, "t"));
    const auto again = [&] {
        styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
        expectSameAsFresh(*doc, *styles, "siblings");
    };
    Node* body = elementById(*doc, "body");
    Node* e = doc->make(NodeType::Element);
    e->name = "span";
    e->ns = Namespace::Html;
    body->insertBefore(e, body->children[0]);   // first of all
    again();
    EXPECT_EQ(styles->styleOf(elementById(*doc, "t")), t_before);   // kept, the very one
    EXPECT_EQ(styles->styleOf(elementById(*doc, "f"))->font_size, 16);
    Node* x = doc->make(NodeType::Element);
    x->name = "span";
    x->ns = Namespace::Html;
    body->insertBefore(x, elementById(*doc, "t"));   // between .a and the p
    again();
    EXPECT_EQ(styles->styleOf(elementById(*doc, "t"))->color.r, 0);
    EXPECT_EQ(styles->styleOf(elementById(*doc, "i"))->color.g, 200);
}

// A rule reading one attribute (attr()), or asking a class by its start: another attribute or
// class of an element keeps what's in it (11st.co.kr's carousels, 1000-1500 elements each
// restyled at each class put on one); the one read or asked for still restyles it.
TEST(Restyle, AttrFunctionAndClassTestsAreTold) {
    auto doc = parseHtml("<!doctype html><style>#z:target i:before{content:attr(data-type)} [class^=ssg-] .c{color:rgb(0,7,0)}"
                         " [class*=\"_cart\"] > p{color:rgb(0,0,7)} .c::after{content:attr(data-n)} [class$=END i] em{margin-top:5px}</style>"
                         "<body><div id=d class=swiper><span id=s class=c data-n=1>x</span><p id=p>y</p><em id=e>z</em></div></body>");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto by = [&](const char* id) { return styles->styleOf(elementById(*doc, id)); };
    const auto set = [&](const char* id, const char* name, const char* value) {
        Node* e = elementById(*doc, id);
        std::erase_if(e->attrs, [&](const Attribute& a) { return a.name == name; });
        if (value) e->attrs.push_back({name, value});
        auto next = StyledDocument::withStyleAttributes({}, {e}, *doc, css::MediaContext{800, 600}, {}, {}, nullptr, *styles);
        ASSERT_TRUE(next);
        styles = std::move(next);
        expectSameAsFresh(*doc, *styles, value ? value : "none");
    };
    const ComputedStyle *s0 = by("s"), *p0 = by("p"), *e0 = by("e");
    // Asked by nothing: what's in it is kept.
    set("d", "class", "swiper swiper-initialized");
    set("d", "data-sent", "true");
    EXPECT_EQ(by("s"), s0);
    EXPECT_EQ(by("p"), p0);
    EXPECT_EQ(by("e"), e0);
    // Asked by how it starts, what it has in it, how it ends; and no more.
    set("d", "class", "ssg-a swiper");
    EXPECT_EQ(by("s")->color.g, 7);
    EXPECT_EQ(by("p")->color.b, 0);
    s0 = by("s");
    set("d", "class", "ssg-b swiper");   // (asked the same, and answered the same)
    EXPECT_EQ(by("s"), s0);
    set("d", "class", "a_cart__tail");
    EXPECT_EQ(by("s")->color.g, 0);
    EXPECT_EQ(by("p")->color.b, 7);
    set("d", "class", "the-end");
    EXPECT_EQ(by("p")->color.b, 0);
    EXPECT_FLOAT_EQ(by("e")->margin[Top].px, 5);
    set("d", "class", nullptr);
    EXPECT_FLOAT_EQ(by("e")->margin[Top].px, 0);
    // The attribute read: the element's own styled again, its ::after with it.
    s0 = by("s");
    set("s", "data-n", "2");
    EXPECT_NE(by("s"), s0);
    const ComputedStyle* after = styles->afterOf(elementById(*doc, "s"));
    ASSERT_TRUE(after);
    EXPECT_NE(after->content.find('2'), std::string::npos);
}
// One whose name isn't told (attr(ns|x)): any attribute might be read.
TEST(Restyle, AttrFunctionNotTold) {
    auto doc = parseHtml("<!doctype html><style>i:before{content:attr(ns|x)}</style><body><div id=d><p id=p>y</p></div></body>");
    StyledDocument styles(*doc, css::MediaContext{800, 600});
    Node* d = elementById(*doc, "d");
    const ComputedStyle* p0 = styles.styleOf(elementById(*doc, "p"));
    d->attrs.push_back({"data-x", "1"});
    auto next = StyledDocument::withStyleAttributes({}, {d}, *doc, css::MediaContext{800, 600}, {}, {}, nullptr, styles);
    ASSERT_TRUE(next);
    EXPECT_NE(next->styleOf(elementById(*doc, "p")), p0);
}

// An element put in before one with much in it, with a rule asking of any element what's
// before it (`* + x`): what's in that one is kept (youtube.com's hidden <iframe> before the
// page restyled all of it), but for what a rule asks for it (`.a + .b .c`, `section:first-child
// > i`), and what it takes of a style that changed (an inherited colour).
// An attribute or class asked only of the element itself (`app[watch]`, `.big`): what's in
// it is kept when it changes, unless its own style changed what they inherit; one asked
// of it for others (`app[theater] .c`, `.dark p`, :has(), a table's cellpadding) still
// restyles them, each as styling afresh has it.
TEST(Restyle, OwnAttributesKeepWhatsIn) {
    auto doc = parseHtml("<!doctype html><style>app[watch]{margin-top:3px} app[tint]{color:rgb(7,0,0)} app[theater] .c{color:rgb(0,7,0)}"
                         " .big{padding-top:2px} .dark p{color:rgb(0,0,7)} :is(.x .y){font-size:31px} span{margin-left:1px}"
                         " div:has(> [mark]) span{font-size:29px}</style>"
                         "<body><app id=app><div id=d><span id=s class=c>x</span><p id=p>y</p><b class=y id=y>z</b></div></app>"
                         "<table id=t><tr><td id=td>c</td></tr></table></body>");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto by = [&](const char* id) { return styles->styleOf(elementById(*doc, id)); };
    const auto again = [&](Node* changed, const char* what) {
        auto next = StyledDocument::withStyleAttributes({}, {changed}, *doc, css::MediaContext{800, 600}, {}, {}, nullptr, *styles);
        ASSERT_TRUE(next);
        styles = std::move(next);
        expectSameAsFresh(*doc, *styles, what);
    };
    const auto set = [](Node* e, const char* name, const char* value) {
        for (Attribute& a : e->attrs)
            if (a.name == name) { a.value = value; return; }
        e->attrs.push_back({name, value});
    };
    const auto unset = [](Node* e, const char* name) {
        std::erase_if(e->attrs, [&](const Attribute& a) { return a.name == name; });
    };
    Node* app = elementById(*doc, "app");
    Node* d = elementById(*doc, "d");
    const ComputedStyle* s0 = by("s");
    const ComputedStyle* p0 = by("p");
    // Asked of <app> only: its own margin, and what's in it kept.
    set(app, "watch", "");
    again(app, "own attribute");
    EXPECT_FLOAT_EQ(by("app")->margin[Top].px, 3);
    EXPECT_EQ(by("s"), s0);
    EXPECT_EQ(by("p"), p0);
    set(app, "class", "big other");
    again(app, "own class");
    EXPECT_EQ(by("s"), s0);
    // Its own colour changes what's in it (inherited).
    set(app, "tint", "");
    again(app, "inherited");
    EXPECT_EQ(by("p")->color.r, 7);
    unset(app, "tint");
    again(app, "inherited, back");
    EXPECT_EQ(by("p")->color.r, 0);
    // Asked of it for what's in it.
    set(app, "theater", "");
    again(app, "context attribute");
    EXPECT_EQ(by("s")->color.g, 7);
    set(app, "class", "big dark");
    again(app, "context class");
    EXPECT_EQ(by("p")->color.b, 7);
    set(d, "class", "x");
    again(d, "context class in :is()");
    EXPECT_EQ(by("y")->font_size, 31);
    // :has() of an attribute under <div>.
    set(elementById(*doc, "p"), "mark", "");
    again(elementById(*doc, "p"), ":has() attribute");
    EXPECT_EQ(by("s")->font_size, 29);
    // A table's cellpadding is its cells' padding.
    Node* table = elementById(*doc, "t");
    set(table, "cellpadding", "6");
    again(table, "cellpadding");
    EXPECT_FLOAT_EQ(by("td")->padding[Top].px, 6);
}

TEST(Restyle, PutInBeforeMuch) {
    auto doc = parseHtml("<!doctype html><style>* + main{color:rgb(9,0,0)} .a + .b .c{color:rgb(0,9,0)} section:first-child > i{font-size:30px}"
                         " span{margin-top:1px}</style><body id=body><b id=first></b><main id=m><div><span id=in>x</span><p><span id=deep>y</span></p></div></main>"
                         "<div class=b id=b><span class=c id=c>z</span></div><section id=s><i id=i>i</i></section></body>");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto by = [&](const char* id) { return styles->styleOf(elementById(*doc, id)); };
    ASSERT_EQ(by("in")->color.r, 9);
    const auto again = [&](std::vector<const Node*> changed) {
        auto next = StyledDocument::withStyleAttributes({}, changed, *doc, css::MediaContext{800, 600}, {}, {}, nullptr, *styles);
        ASSERT_TRUE(next);
        styles = std::move(next);
        expectSameAsFresh(*doc, *styles, "put in before");
    };
    Node* body = elementById(*doc, "body");
    const auto put = [&](const char* tag, Node* before, const char* cls = nullptr) {
        Node* e = doc->make(NodeType::Element);
        e->name = tag;
        e->ns = Namespace::Html;
        if (cls) e->attrs.push_back({"class", cls});
        body->insertBefore(e, before);
        return e;
    };
    // Put in before <main>: still red, and what's in it kept.
    const ComputedStyle* deep = by("deep");
    put("iframe", elementById(*doc, "m"));
    again({body});
    EXPECT_EQ(by("deep"), deep);
    EXPECT_EQ(by("deep")->color.r, 9);
    // <main> first now: not red, nor what takes its colour.
    body->remove(body->children[0]);
    body->remove(body->children[0]);
    again({body});
    EXPECT_EQ(by("in")->color.r, 0);
    EXPECT_EQ(by("deep")->color.r, 0);
    // `.a` put before `.b`: what's in it is green.
    put("div", elementById(*doc, "b"), "a");
    again({body});
    EXPECT_EQ(by("c")->color.g, 9);
    // <section> made first: its <i> is bigger.
    for (const Node* c : std::vector<Node*>(body->children.begin(), body->children.end()))
        if (c != elementById(*doc, "s")) body->remove(const_cast<Node*>(c));
    again({body});
    EXPECT_FLOAT_EQ(by("i")->font_size, 30);
}

// Elements put in, taken out and changed at random under rules looking at siblings
// (`+`, `~`, :nth-child, :first-of-type, :has()), styled again keeping what's kept (all
// of it walked, and only what changed): as styling it all gives.
TEST(Restyle, SiblingsPutInAndTakenOut) {
    uint32_t seed = std::getenv("FUZZ_SEED") ? static_cast<uint32_t>(std::atoi(std::getenv("FUZZ_SEED"))) : 23;
    const int rounds = std::getenv("FUZZ_ROUNDS") ? std::atoi(std::getenv("FUZZ_ROUNDS")) : 30;
    const auto rnd = [&seed](uint32_t n) {
        seed = seed * 1664525 + 1013904223;
        return (seed >> 8) % n;
    };
    const std::string classes[] = {"a", "b", "c", "d"}, tags[] = {"div", "p", "span", "li", "iframe"};
    const auto simple = [&]() -> std::string {
        switch (rnd(14)) {
            case 0: return tags[rnd(5)];
            case 1: return "." + classes[rnd(4)] + ":first-child";
            case 2: return ":first-child";
            case 3: return tags[rnd(4)] + ":nth-child(" + std::to_string(rnd(3) + 1) + "n)";
            case 4: return ":nth-child(2n+1)";
            case 5: return tags[rnd(4)] + ":first-of-type";
            case 6: return ":nth-of-type(" + std::to_string(rnd(3) + 1) + ")";
            case 7: return "." + classes[rnd(4)] + ":has(+ ." + classes[rnd(4)] + ")";
            case 8: return tags[rnd(4)] + ":has(." + classes[rnd(4)] + ")";
            case 9: return ":nth-child(odd of ." + classes[rnd(4)] + ")";
            case 10: return ":only-child";
            case 11: return "[data-x]";
            default: return "." + classes[rnd(4)];
        }
    };
    const auto rule = [&] {
        std::string css = simple();
        for (uint32_t n = rnd(3); n; --n) css += std::string(rnd(3) == 0 ? " " : rnd(3) == 0 ? ">" : rnd(2) ? "+" : "~") + simple();
        return css + "{color:rgb(" + std::to_string(rnd(250) + 1) + ",0,0)}";
    };
    size_t parts = 0;
    for (int r = 0; r < rounds; ++r) {
        std::string css;
        for (uint32_t n = rnd(4) + 2; n; --n) css += rule();
        std::string html = "<!doctype html><style>" + css + "</style><body id=body>";
        for (int i = 0; i < 30; ++i) html += "<" + tags[rnd(4)] + " class='" + classes[rnd(4)] + "'>" + (rnd(3) ? "</div></p></span></li>" : "");
        auto doc = parseHtml(html);
        auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
        const auto elements = [&] {
            std::vector<Node*> all;
            std::vector<Node*> todo{elementById(*doc, "body")};
            while (!todo.empty()) {
                Node* n = todo.back();
                todo.pop_back();
                all.push_back(n);
                for (Node* c : n->children)
                    if (c->isElement()) todo.push_back(c);
            }
            return all;
        };
        for (int k = 0; k < 25; ++k) {
            std::vector<Node*> all = elements();
            Node* const n = all[rnd(static_cast<uint32_t>(all.size()))];
            std::vector<const Node*> attributes;
            switch (rnd(4)) {
                case 0: case 1: {   // one put in, anywhere among n's children
                    // (Half of them what no rule looks at, as an ad's <iframe> or a script's <em>.)
                    Node* e = doc->make(NodeType::Element);
                    const bool unseen = rnd(2);
                    e->name = unseen ? "em" : tags[rnd(5)];
                    e->ns = Namespace::Html;
                    if (!unseen && rnd(2)) e->attrs.push_back({"class", classes[rnd(4)]});
                    n->insertBefore(e, n->children.empty() || rnd(3) == 0 ? nullptr : n->children[rnd(static_cast<uint32_t>(n->children.size()))]);
                    attributes.push_back(n);
                    break;
                }
                case 2: {   // n taken out
                    if (!n->parent || n == elementById(*doc, "body")) break;
                    Node* parent = n->parent;
                    parent->remove(n);
                    attributes.push_back(parent);
                    attributes.push_back(n);
                    break;
                }
                default:
                    setAttribute(n, rnd(3) ? "class" : "data-x", classes[rnd(4)]);
                    attributes.push_back(n);
                    break;
            }
            std::unique_ptr<StyledDocument> made;
            if (rnd(2))
                made = StyledDocument::withStyleAttributes({}, attributes, *doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                           StyledDocument::ChMeasure{}, nullptr, *styles);
            if (made) ++parts;
            else made = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
            styles = std::move(made);
            expectSameAsFresh(*doc, *styles, css.c_str());
            if (::testing::Test::HasFailure()) {
                std::fprintf(stderr, "round %d step %d\n", r, k);
                return;
            }
        }
    }
    EXPECT_GT(parts, 0u);
}

// A :has() told only by what it looks for (`.x :has(> .icon)`): a change under what it's
// asked of styles again that, and nothing beside it that matches as it did (youtube.com's
// had its whole page styled again a dozen times a second).
TEST(Restyle, AnAnchorlessHasInPart) {
    auto doc = parseHtml(R"(<!doctype html><style>
        .list :has(> .icon) { color: rgb(4, 5, 6) }
        :has(> .open) .note { font-size: 25px }
        .big { font-size: 30px }
      </style>
      <div id=page><section id=side><p id=para>x</p><u class=icon>i</u></section>
      <div id=box class=list><b id=b><i id=i>y</i></b><em class=note id=note>n</em></div></div>)");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    const auto change = [&](const char* id, const char* classes, const char* step) {
        Node* n = elementById(*doc, id);
        setAttribute(n, "class", classes);
        auto made = StyledDocument::withStyleAttributes({}, {n}, *doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                        StyledDocument::ChMeasure{}, nullptr, *styles);
        ASSERT_TRUE(made) << step;
        styles = std::move(made);
        expectSameAsFresh(*doc, *styles, step);
    };
    const ComputedStyle* para = styles->styleOf(elementById(*doc, "para"));
    change("i", "big", "one no :has() looks for");
    change("i", "icon", "one it does");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "b"))->color, (Color{4, 5, 6, 255}));
    EXPECT_EQ(styles->styleOf(elementById(*doc, "para")), para);   // kept
    change("i", "", "and no more");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "b"))->color, (Color{0, 0, 0, 255}));
    change("b", "open", "for another element");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "note"))->font_size, 25);
    change("b", "", "nor for it");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "note"))->font_size, 16);
}

// The same with rules, elements and changes at random: as styling it all gives.
TEST(Restyle, AnchorlessHasInPartAtRandom) {
    uint32_t seed = std::getenv("FUZZ_SEED") ? static_cast<uint32_t>(std::atoi(std::getenv("FUZZ_SEED"))) : 23;
    const int rounds = std::getenv("FUZZ_ROUNDS") ? std::atoi(std::getenv("FUZZ_ROUNDS")) : 40;
    const auto rnd = [&seed](uint32_t n) {
        seed = seed * 1664525 + 1013904223;
        return (seed >> 8) % n;
    };
    static const char* const kClasses[] = {"a", "b", "c", "d"};
    static const char* const kTags[] = {"div", "p", "span", "b"};
    static const char* const kJoins[] = {" ", ">", "+", "~"};
    const auto cls = [&] { return "." + std::string(kClasses[rnd(4)]); };
    const auto has = [&] {
        std::string arg = std::string(rnd(3) ? "" : kJoins[1 + rnd(3)]) + cls();
        if (rnd(3) == 0) arg += kJoins[rnd(4)] + cls();
        if (rnd(4) == 0) arg += ":not(" + cls() + ")";
        return ":has(" + arg + ")";
    };
    size_t parts = 0, tried = 0;
    for (int r = 0; r < rounds; ++r) {
        std::string css;
        for (int i = 0; i < 4; ++i) {
            std::string sel;
            switch (rnd(7)) {
                case 0: sel = has(); break;
                case 1: sel = cls() + " " + has(); break;
                case 2: sel = has() + kJoins[rnd(4)] + cls(); break;
                case 3: sel = cls() + kJoins[rnd(4)] + ":not(" + has() + ")"; break;
                case 4: sel = ":is(" + has() + "," + cls() + ") " + kTags[rnd(4)]; break;
                case 5: sel = has() + " " + has(); break;
                default: sel = cls() + has(); break;
            }
            css += sel + (rnd(5) == 0 ? "{display:none}" : rnd(2) ? "{color:rgb(" + std::to_string(rnd(200)) + ",0,0)}" : "{font-size:" + std::to_string(rnd(40) + 5) + "px}");
        }
        auto doc = parseHtml("<!doctype html><style>" + css + "</style><body id=body></body>");
        const auto put = [&](Node* parent) {
            Node* e = doc->make(NodeType::Element);
            e->name = kTags[rnd(4)];
            e->ns = Namespace::Html;
            if (rnd(2)) e->attrs.push_back({"class", kClasses[rnd(4)]});
            parent->insertBefore(e, parent->children.empty() || rnd(2) ? nullptr : parent->children[rnd(static_cast<uint32_t>(parent->children.size()))]);
            return e;
        };
        Node* const body = elementById(*doc, "body");
        std::vector<Node*> all{body};
        for (int i = 0; i < 25; ++i) all.push_back(put(all[rnd(static_cast<uint32_t>(all.size()))]));
        auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
        for (int k = 0; k < 25; ++k) {
            std::vector<const Node*> attributes;
            for (uint32_t c = 1 + rnd(3); c; --c) {
                Node* const n = all[rnd(static_cast<uint32_t>(all.size()))];
                Node* const to = all[rnd(static_cast<uint32_t>(all.size()))];
                bool under = n == body;   // (`to` in n: can't go there)
                for (const Node* p = to; p; p = p->parent) under = under || p == n;
                switch (rnd(5)) {
                    case 0:
                        if (all.size() < 60) all.push_back(put(n));
                        attributes.push_back(n);
                        break;
                    case 1: case 2:   // moved, or taken out (and maybe put back later)
                        if (under) break;
                        if (Node* from = n->parent) {
                            from->remove(n);
                            attributes.push_back(from);
                            attributes.push_back(n);
                        }
                        if (rnd(3)) {
                            to->insertBefore(n, to->children.empty() || rnd(2) ? nullptr : to->children[0]);
                            attributes.push_back(to);
                        }
                        break;
                    default:
                        setAttribute(n, "class", rnd(4) ? kClasses[rnd(4)] : "");
                        attributes.push_back(n);
                        break;
                }
            }
            ++tried;
            auto made = StyledDocument::withStyleAttributes({}, attributes, *doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                            StyledDocument::ChMeasure{}, nullptr, *styles);
            if (made) ++parts;
            else made = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
            styles = std::move(made);
            expectSameAsFresh(*doc, *styles, css.c_str());
            if (::testing::Test::HasFailure()) {
                std::fprintf(stderr, "round %d step %d\n", r, k);
                return;
            }
        }
    }
    EXPECT_GT(parts, tried * 3 / 4);
}

// What's in each element is kept from one restyle to the next: of one taken out, changed
// while out of the page (which nobody's told of) and put back, it isn't.
TEST(Restyle, ChangedWhileOutOfThePage) {
    auto doc = parseHtml(R"(<!doctype html><style>
        .list :has(.icon) { color: rgb(4, 5, 6) }
        .list:has(.open) { font-size: 25px }
      </style>
      <div id=box class=list><section id=slot><b id=b><i id=i><u id=u>y</u></i></b></section><em id=other>n</em></div>)");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    Node* const box = elementById(*doc, "box");
    Node* const slot = elementById(*doc, "slot");
    Node* const b = elementById(*doc, "b");
    Node* const u = elementById(*doc, "u");
    const auto restyle = [&](const std::vector<const Node*>& told, const char* step) {
        auto made = StyledDocument::withStyleAttributes({}, told, *doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                        StyledDocument::ChMeasure{}, nullptr, *styles);
        ASSERT_TRUE(made) << step;
        styles = std::move(made);
        expectSameAsFresh(*doc, *styles, step);
    };
    restyle({u}, "nothing yet");
    for (const char* cls : {"icon", "open", "", "icon"}) {
        slot->remove(b);
        restyle({slot}, "taken out");
        setAttribute(u, "class", cls);   // (not told)
        slot->insertBefore(b, nullptr);
        restyle({slot}, "put back");
        EXPECT_EQ(styles->styleOf(slot)->color, (std::string_view(cls) == "icon" ? Color{4, 5, 6, 255} : Color{0, 0, 0, 255})) << cls;
        EXPECT_EQ(styles->styleOf(box)->font_size, std::string_view(cls) == "open" ? 25 : 16) << cls;
    }
}

// A part that stays hidden isn't gone through at each restyle (YouTube's page left behind, its
// 18,000 elements): what's put in it, with styles from where it was, loses them all the same,
// a new element around it or not; and shown again, it's styled.
TEST(Restyle, AHiddenPartWithThingsPutIn) {
    auto doc = parseHtml(R"(<!doctype html><style>
        .off { display: none }
        .page:has(.mark) { color: rgb(4, 5, 6) }
        b { color: rgb(7, 8, 9) }
      </style>
      <div id=app class=page><div id=old class=off><p id=p>was <i id=i>here</i></p></div>
      <div id=now><b id=b><u id=u>y</u></b><span id=s>z</span></div></div>)");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
    Node* const old = elementById(*doc, "old");
    Node* const now = elementById(*doc, "now");
    Node* const b = elementById(*doc, "b");
    Node* const s = elementById(*doc, "s");
    const auto restyle = [&](const std::vector<const Node*>& told, const char* step) {
        auto made = StyledDocument::withStyleAttributes({}, told, *doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{},
                                                        StyledDocument::ChMeasure{}, nullptr, *styles);
        ASSERT_TRUE(made) << step;
        styles = std::move(made);
        expectSameAsFresh(*doc, *styles, step);
    };
    EXPECT_EQ(styles->styleOf(elementById(*doc, "p")), nullptr);
    setAttribute(s, "class", "mark");
    restyle({s}, "beside the hidden part");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "p")), nullptr);
    // One styled where it was, put in the hidden part.
    now->remove(b);
    old->insertBefore(b, nullptr);
    restyle({now, old, b}, "put in");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "u")), nullptr);
    setAttribute(s, "class", "");
    restyle({s}, "beside it again");
    // Shown: all of it styled.
    setAttribute(old, "class", "");
    restyle({old}, "shown");
    ASSERT_NE(styles->styleOf(elementById(*doc, "i")), nullptr);
    EXPECT_EQ(styles->styleOf(b)->color, (Color{7, 8, 9, 255}));
    setAttribute(old, "class", "off");
    restyle({old}, "hidden again");
    EXPECT_EQ(styles->styleOf(elementById(*doc, "i")), nullptr);
    setAttribute(s, "class", "mark");
    restyle({s}, "and beside it once more");
}

// What a rule's :has() finds (by what's kept of each element, for a class or a tag) is what
// querySelector's does, which walks what's in each.
TEST(Restyle, HasFindsWhatQueriesDo) {
    uint32_t seed = std::getenv("FUZZ_SEED") ? static_cast<uint32_t>(std::atoi(std::getenv("FUZZ_SEED"))) : 41;
    const int rounds = std::getenv("FUZZ_ROUNDS") ? std::atoi(std::getenv("FUZZ_ROUNDS")) : 150;
    const auto rnd = [&seed](uint32_t n) {
        seed = seed * 1664525 + 1013904223;
        return (seed >> 8) % n;
    };
    static const char* const kEnds[] = {".a", ".b", "p", "b.a", ".a.b", ":not(.a)", "[class]", "span", ".b:first-child", "svg", "#n7"};
    static const char* const kStarts[] = {"", "div", ".a ", ".b>", "p~"};
    static const char* const kLeads[] = {"", "", ">", "+", "~"};
    static const char* const kJoins[] = {" ", ">", "+", "~"};
    static const char* const kTags[] = {"div", "p", "span", "b", "svg"};
    static const char* const kClasses[] = {"a", "b", "a b", "a a", " b  c ", ""};
    size_t hits = 0;
    for (int r = 0; r < rounds; ++r) {
        std::string sel = kStarts[rnd(5)];
        sel += std::string(rnd(4) ? ":has(" : ":not(:has(") + kLeads[rnd(5)] + kEnds[rnd(11)];
        const bool negated = sel.find(":not(:has(") != std::string::npos;
        if (rnd(3) == 0) sel += kJoins[rnd(4)] + std::string(kEnds[rnd(11)]);
        if (rnd(4) == 0) sel += "," + std::string(kEnds[rnd(11)]);
        sel += negated ? "))" : ")";
        auto doc = parseHtml("<!doctype html><style>*{color:rgb(1,1,1)}:root " + sel + "{color:rgb(9,9,9)!important}</style><body id=body></body>");
        std::vector<Node*> all{elementById(*doc, "body")};
        for (int i = 0; i < 40; ++i) {
            Node* e = doc->make(NodeType::Element);
            e->name = kTags[rnd(5)];
            e->ns = e->name == "svg" ? Namespace::Svg : Namespace::Html;
            e->attrs.push_back({"id", "n" + std::to_string(i)});
            if (rnd(3)) e->attrs.push_back({"class", kClasses[rnd(6)]});
            all[rnd(static_cast<uint32_t>(all.size()))]->insertBefore(e, nullptr);
            all.push_back(e);
        }
        const StyledDocument styles(*doc, css::MediaContext{800, 600});
        const auto parsed = parseSelectors(":root " + sel);
        ASSERT_TRUE(parsed) << sel;
        for (const Node* n : all) {
            const ComputedStyle* st = styles.styleOf(n);
            ASSERT_NE(st, nullptr) << sel;
            const bool found = matchesSelectors(n, *parsed);
            hits += found;
            ASSERT_EQ(st->color == (Color{9, 9, 9, 255}), found) << sel << " #" << *n->attr("id") << " round " << r;
        }
    }
    EXPECT_GT(hits, 0u);
}

// Style attributes changed at random, styled again with only those: as styling it all gives.
TEST(Restyle, StyleAttributesOnly) {
    uint32_t seed = std::getenv("FUZZ_SEED") ? static_cast<uint32_t>(std::atoi(std::getenv("FUZZ_SEED"))) : 99;
    const int rounds = std::getenv("FUZZ_ROUNDS") ? std::atoi(std::getenv("FUZZ_ROUNDS")) : 40;
    const auto rnd = [&seed](uint32_t n) {
        seed = seed * 1664525 + 1013904223;
        return (seed >> 8) % n;
    };
    static const char* const kStyles[] = {"", "color:red", "display:none", "width:10px", "font-size:30px;color:inherit", "--v:7px", "--v:9px;opacity:.5", "display:block;margin:inherit",
                                          "transform:scale(2)", "visibility:hidden", "container-type:inline-size", "display:contents", "all:unset", "letter-spacing:2px"};
    size_t parts = 0, kept = 0;
    for (int round = 0; round < rounds; ++round) {
        const std::string html = "<!doctype html><style>p{padding-left:var(--v,1px)} div>p+b{color:blue} :is(i,b):first-child{width:5em} p::before{content:'x';color:inherit}"
                                 ".a .b{font-weight:700} div:has(> .b) i{opacity:.3} b{margin:inherit} u{font-size:2em} " + std::string(round % 7 == 0 ? "[style*=red]{width:77px}" : "") + "</style><div id=r></div>";
        auto doc = parseHtml(html);
        std::vector<Node*> all{const_cast<Node*>(elementById(*doc, "r"))};
        for (int i = 0; i < 30; ++i) {
            static const char* const kTags[] = {"div", "p", "b", "i", "u", "span"};
            Node* n = doc->make(NodeType::Element);
            n->name = kTags[rnd(6)];
            n->ns = Namespace::Html;
            if (rnd(3) == 0) n->attrs.push_back({"class", rnd(2) ? "a" : "b"});
            if (rnd(3) == 0) n->attrs.push_back({"style", kStyles[rnd(std::size(kStyles))]});
            all[rnd(static_cast<uint32_t>(all.size()))]->insertBefore(n, nullptr);
            all.push_back(n);
        }
        auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600});
        for (int step = 0; step < 20; ++step) {
            std::vector<const Node*> changed;
            const uint32_t how_many = 1 + rnd(3);
            for (uint32_t k = 0; k < how_many; ++k) {
                Node* n = all[rnd(static_cast<uint32_t>(all.size()))];
                setAttribute(n, "style", kStyles[rnd(std::size(kStyles))]);
                changed.push_back(n);
            }
            auto next = StyledDocument::withStyleAttributes(changed, {}, *doc, css::MediaContext{800, 600}, {}, {}, nullptr, *styles);
            // (With a selector asking about style attributes, their changes are taken as any
            // other attribute's: styled in part all the same.)
            ASSERT_NE(next, nullptr) << round;
            if (next) ++parts;
            else next = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
            const StyledDocument fresh(*doc, css::MediaContext{800, 600});
            const bool all_same = next->allKept();
            kept += all_same;
            for (const Node* n : all) {
                const ComputedStyle *a = next->styleOf(n), *b = fresh.styleOf(n);
                ASSERT_EQ(a != nullptr, b != nullptr) << round << " " << step << " " << n->name;
                if (all_same) ASSERT_EQ(a, styles->styleOf(n)) << round << " " << step;
                if (!a) continue;
                ASSERT_EQ(a->color, b->color) << round << " " << step << " " << n->name;
                ASSERT_EQ(a->display, b->display) << round << " " << step << " " << n->name;
                ASSERT_FLOAT_EQ(a->font_size, b->font_size) << round << " " << step << " " << n->name;
                ASSERT_FLOAT_EQ(a->width.px, b->width.px) << round << " " << step << " " << n->name;
                ASSERT_FLOAT_EQ(a->padding[3].px, b->padding[3].px) << round << " " << step << " " << n->name;
                ASSERT_FLOAT_EQ(a->margin[0].px, b->margin[0].px) << round << " " << step << " " << n->name;
                ASSERT_FLOAT_EQ(a->opacity, b->opacity) << round << " " << step << " " << n->name;
                ASSERT_EQ(a->font_weight, b->font_weight) << round << " " << step << " " << n->name;
                ASSERT_EQ(a->hidden, b->hidden) << round << " " << step << " " << n->name;
                const ComputedStyle *pa = next->beforeOf(n), *pb = fresh.beforeOf(n);
                ASSERT_EQ(pa != nullptr, pb != nullptr) << round << " " << step << " " << n->name;
                if (pa) ASSERT_EQ(pa->color, pb->color) << round << " " << step << " " << n->name;
            }
            ASSERT_EQ(next->containers().size(), fresh.containers().size()) << round << " " << step;
            styles = std::move(next);
        }
    }
    EXPECT_GT(parts, static_cast<size_t>(rounds) * 10);
    EXPECT_GT(kept, 0u);
}

TEST(CustomProperties, AsText) {
    auto doc = parseHtml(R"(<!doctype html><style>:root{--r: 5px; --bad: var(--none); --f: var(--none, 2em)}
        #a{--c:red;--u:url(x.svg);--k: calc(1px + var(--r)) , "q\"t" #fff;--l:var(--l)}</style><p id=a>x</p>)");
    const StyledDocument styles(*doc, css::MediaContext{800, 600});
    const ComputedStyle& s = *styles.styleOf(elementById(*doc, "a"));
    EXPECT_EQ(customPropertyText(s, "--r"), "5px");
    EXPECT_EQ(customPropertyText(s, "--c"), "red");
    EXPECT_EQ(customPropertyText(s, "--u"), "url(x.svg)");
    EXPECT_EQ(customPropertyText(s, "--k"), "calc(1px + 5px) , \"q\\\"t\" #fff");
    EXPECT_EQ(customPropertyText(s, "--bad"), "");
    EXPECT_EQ(customPropertyText(s, "--f"), "2em");
    EXPECT_EQ(customPropertyText(s, "--l"), "");   // (of itself)
    EXPECT_EQ(customPropertyText(s, "--none"), "");
}

// An ended animation held by fill-mode forwards lays only what it moves over the element:
// its own style's other changes show (daum.net's trend ticker items, shown with
// display: block after their rolling animation ended, stayed display: none).
TEST(Motion, HeldAnimationLetsTheRestOfTheStyleChange) {
    auto doc = parseHtml(R"(<!doctype html><style>
        li { animation: up .5s forwards } @keyframes up { from { opacity: 0 } to { opacity: 1 } }</style>
        <ol><li id=a style="display: none">a</li><li id=b>b</li></ol>)");
    Animator an;
    std::unique_ptr<StyledDocument> styles;
    const auto restyle = [&](double t) {
        auto next = std::make_unique<StyledDocument>(*doc, css::MediaContext{800, 600}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
        an.styled(*next, styles.get(), t);
        an.tick(*next, t);
        styles = std::move(next);
    };
    const auto of = [&](const char* id) { return styles->styleOf(elementById(*doc, id)); };
    restyle(0);
    restyle(2);   // ended, held
    EXPECT_FLOAT_EQ(of("b")->opacity, 1);
    setAttribute(elementById(*doc, "a"), "style", "display: block");
    setAttribute(elementById(*doc, "b"), "style", "display: none");
    restyle(3);
    EXPECT_EQ(of("a")->display, Display::Block);
    EXPECT_EQ(of("b")->display, Display::None);
}

// NodeMap does as std::unordered_map does, through growing and erasing.
TEST(NodeMap, AsUnorderedMap) {
    std::vector<char> nodes(4096);   // (only addresses: never looked at)
    const auto node = [&](size_t i) { return reinterpret_cast<const Node*>(&nodes[i * 8 % nodes.size()]); };
    NodeMap<int> map;
    std::unordered_map<const Node*, int> want;
    uint64_t r = 12345;
    for (int step = 0; step < 200000; ++step) {
        r = r * 6364136223846793005ull + 1442695040888963407ull;
        const Node* k = node((r >> 33) % 512);
        switch ((r >> 20) % 5) {
            case 0:
            case 1: map[k] = step; want[k] = step; break;
            case 2: EXPECT_EQ(map.erase(k), want.erase(k)); break;
            case 3: {
                const auto it = map.find(k);
                const auto w = want.find(k);
                ASSERT_EQ(it == map.end(), w == want.end());
                if (w != want.end()) EXPECT_EQ(it->second, w->second);
                break;
            }
            default:
                if ((r >> 40) % 1000 == 0) {
                    map.clear();
                    want.clear();
                }
        }
        ASSERT_EQ(map.size(), want.size());
    }
    size_t seen = 0;
    for (const auto& [k, v] : map) {
        ++seen;
        EXPECT_EQ(want.at(k), v);
    }
    EXPECT_EQ(seen, want.size());
    const NodeMap<int> copy = map;
    EXPECT_EQ(copy.size(), map.size());
}

// cqw in font-size is the container's width, as in any other length (bun.sh's headline,
// font-size: min(14.2cqw, 6rem), took the viewport's and ran off the page).
TEST(Containers, FontSizeInContainerUnits) {
    auto doc = parseHtml(R"(<!doctype html><style>#c { container-type: inline-size }
        #p { font-size: 10cqw } #h { font-size: min(14.2cqw, 6rem) } #e { font-size: 2em }</style>
        <div id=c><p id=p>x</p><h1 id=h>y</h1><b id=e>z</b></div>)");
    css::ContainerSizes sizes;
    sizes[elementById(*doc, "c")] = {500, 0};
    StyledDocument styles(*doc, css::MediaContext{1200, 600, &sizes});
    const auto by = [&](const char* id) { return styles.styleOf(elementById(*doc, id)); };
    EXPECT_FLOAT_EQ(by("p")->font_size, 50);
    EXPECT_FLOAT_EQ(by("h")->font_size, 71);
    EXPECT_FLOAT_EQ(by("e")->font_size, 32);
}

// Relative colours, rgb(from <colour> r g b / alpha), and a gradient line naming the colour
// space it's mixed in: nextjs.org's hero fade, linear-gradient(to bottom in srgb,
// rgb(from var(--bg) r g b / 0), ...), was dropped whole and its outlined logo didn't fade.
TEST(Cascade, ALayersOwnRulesBeatItsSublayers) {
    // rescript-lang.org: .hl-1 in utilities.components, .text-gray-60 in utilities
    // itself, which wins, whatever the order the second sheet names them in.
    auto s = style(R"(<style>
        @layer base, components, utilities;
        @layer utilities { .g { color: rgb(1, 2, 3) } }
      </style><style>
        @layer utilities { @layer components { .h { color: rgb(9, 9, 9) } } .k { color: rgb(4, 4, 4) } }
        @layer components { .k { color: rgb(7, 7, 7) } .m { color: rgb(5, 5, 5) } }
        @layer utilities.inner { .m { color: rgb(6, 6, 6) } }
      </style><p id=a class="h g"></p><p id=b class="k"></p><p id=c class="m"></p>)");
    EXPECT_EQ(s.of("a").color, (Color{1, 2, 3, 255}));
    EXPECT_EQ(s.of("b").color, (Color{4, 4, 4, 255}));   // utilities over components
    EXPECT_EQ(s.of("c").color, (Color{6, 6, 6, 255}));   // a sublayer of utilities still over components
}

TEST(Values, RelativeColoursAndGradientColourSpaces) {
    auto s = style(R"(<style>
        :root { --bg: #fafafa }
        #a { color: rgb(from var(--bg) r g b / 0.5) }
        #b { color: rgb(from rgb(10 20 30) calc(r * 2) g 0) }
        #c { color: rgb(from red b r g / calc(alpha / 4)) }
        #d { color: rgb(1, 2, 3); color: rgb(from red q g b) }
        #g { background: linear-gradient(to bottom in srgb, rgb(from var(--bg) r g b / 0), var(--bg) 88%) }
        #h { background: linear-gradient(in oklch longer hue, red, blue) }
        #i { background: radial-gradient(circle in srgb at 10px 10px, red, blue) }
      </style><p id=a></p><p id=b></p><p id=c></p><p id=d></p><div id=g></div><div id=h></div><div id=i></div>)");
    EXPECT_EQ(s.of("a").color, (Color{250, 250, 250, 128}));
    EXPECT_EQ(s.of("b").color, (Color{20, 20, 0, 255}));
    EXPECT_EQ(s.of("c").color, (Color{0, 255, 0, 64}));
    EXPECT_EQ(s.of("d").color, (Color{1, 2, 3, 255}));   // (an unknown channel name: not a colour)
    for (const char* id : {"g", "h", "i"}) {
        ASSERT_TRUE(s.of(id).background_layers != nullptr) << id;
        const auto& g = s.of(id).background_layers->images.at(0).gradient;
        ASSERT_TRUE(g != nullptr) << id;
        EXPECT_EQ(g->stops.size(), 2u) << id;
    }
    const auto& g = *s.of("g").background_layers->images.at(0).gradient;
    EXPECT_EQ(g.stops[0].color, (Color{250, 250, 250, 0}));
    EXPECT_FLOAT_EQ(g.angle, 180);
    EXPECT_FLOAT_EQ(s.of("i").background_layers->images.at(0).gradient->center_x.px, 10);
}

// querySelector's class and ~= matching: a whole word of the list, wherever it is, with any
// whitespace around it; not part of a longer one; never an empty word or one with a space.
TEST(Query, ClassWordsWhole) {
    auto doc = parseHtml("<!doctype html><body>"
                         "<p id=a class='x'></p><p id=b class='  wall  x\tbig '></p><p id=c class='membership-wall'></p>"
                         "<p id=d class='wallpaper wall-x'></p><p id=e class=\"one\ntwo\fthree\"></p><p id=f class=''></p>"
                         "<p id=g data-k='a b'></p></body>");
    const auto ids = [&](const char* sel) {
        const auto parsed = parseSelectors(sel);
        EXPECT_TRUE(parsed.has_value()) << sel;
        std::string out;
        if (!parsed) return out;
        for (const Node* n : querySelectorAll(doc->root(), *parsed))
            if (const std::string* id = n->attr("id")) out += *id;
        return out;
    };
    EXPECT_EQ(ids(".x"), "ab");
    EXPECT_EQ(ids(".wall"), "b");
    EXPECT_EQ(ids(".big"), "b");
    EXPECT_EQ(ids(".membership-wall"), "c");
    EXPECT_EQ(ids(".wall-x"), "d");
    EXPECT_EQ(ids(".two"), "e");
    EXPECT_EQ(ids(".three"), "e");
    EXPECT_EQ(ids(".one.two"), "e");
    EXPECT_EQ(ids(".nothing"), "");
    EXPECT_EQ(ids("[class~=wall]"), "b");
    EXPECT_EQ(ids("[data-k~='a b']"), "");   // (a word with a space in it: never one of them)
    EXPECT_EQ(ids("[data-k~=b]"), "g");
    EXPECT_EQ(ids("[class~='']"), "");
}

// @scope (roots) to (limits): its rules hold in the roots, down to the limits. Dropped
// whole before, they left that part of a page without its styles.
TEST(Style, ScopedRules) {
    const Styled s = style(R"HTML(<style>
        p { color: rgb(1, 1, 1) }
        .theme em { color: rgb(9, 9, 9) }
        @scope (.card) to (.content) {
            :scope { color: rgb(2, 2, 2) }
            p { color: rgb(3, 3, 3) }
            .theme b, > i { color: rgb(4, 4, 4) }
            p { & u, span { color: rgb(5, 5, 5) } }
            em { color: rgb(8, 8, 8) }
            @media all { s { color: rgb(6, 6, 6) } }
        }
        @scope (.outer) { @scope (.inner) { q { color: rgb(7, 7, 7) } } }
        @scope (.lim) to (> .stop) { q { color: rgb(10, 10, 10) } }
        </style>
        <p id=out>o</p>
        <div class=theme><div class=card id=card>
            <p id=in>i<span id=nested>n</span></p><b id=b>b</b><i id=child>c</i><s id=s>s</s><em id=em>e</em>
            <div><i id=deeper>d</i></div>
            <div class=content id=content><p id=below>b</p></div>
        </div></div>
        <div class=inner><q id=q1>1</q></div>
        <div class=outer><div class=inner><q id=q2>2</q></div></div>
        <div class=lim><div class=stop><q id=q3>3</q></div><div><div class=stop><q id=q4>4</q></div></div></div>)HTML");
    const auto red = [&](const char* id) { return int(s.of(id).color.r); };
    EXPECT_EQ(1, red("out"));
    EXPECT_EQ(2, red("card"));
    EXPECT_EQ(3, red("in"));
    EXPECT_EQ(5, red("nested"));
    EXPECT_EQ(4, red("b"));        // (.theme is outside: only what's selected must be in)
    EXPECT_EQ(4, red("child"));
    EXPECT_EQ(2, red("deeper"));
    EXPECT_EQ(6, red("s"));
    EXPECT_EQ(9, red("em"));       // (the scope doesn't make it any more specific)
    EXPECT_EQ(1, red("below"));
    EXPECT_EQ(2, red("content"));  // (inherited)
    EXPECT_NE(7, red("q1"));
    EXPECT_EQ(7, red("q2"));
    EXPECT_NE(10, red("q3"));
    EXPECT_EQ(10, red("q4"));
}

// What the address names, a box half on, a group with none chosen, the text's direction.
TEST(Selectors, StatesPagesAskFor) {
    Styled s = style(R"HTML(<style>
        i { color: rgb(1, 1, 1) }
        :target i, :indeterminate + i, option:default, :dir(rtl) > i { color: rgb(2, 2, 2) }
        :scope { background-color: rgb(3, 3, 3) }
        .tab { display: none } .tab:target { display: block }
        </style>
        <div id=one class=tab><i id=i1>1</i></div><div id=two class=tab><i id=i2>2</i></div>
        <input type=checkbox id=box><i id=i3></i>
        <input type=radio name=g><i id=i4></i><input type=radio name=h checked><i id=i5></i>
        <progress></progress><i id=i6></i><progress value=0.5></progress><i id=i7></i>
        <p dir=rtl><i id=i8></i></p><p><i id=i9></i></p>)HTML");
    const auto again = [&] { s.styles = std::make_unique<StyledDocument>(*s.doc, css::MediaContext{800, 600}); };
    const auto red = [&](const char* id) { return int(s.of(id).color.r); };
    EXPECT_EQ(Display::None, s.of("two").display);
    EXPECT_TRUE(setTarget(s.doc->root(), "two"));
    EXPECT_FALSE(setTarget(s.doc->root(), "two"));   // (it is already)
    const_cast<Node*>(s.byId("box"))->mixed = true;
    again();
    EXPECT_EQ(Display::None, s.of("one").display);
    EXPECT_EQ(Display::Block, s.of("two").display);
    EXPECT_EQ(2, red("i2"));
    EXPECT_EQ(2, red("i3"));
    EXPECT_EQ(2, red("i4"));
    EXPECT_EQ(1, red("i5"));
    EXPECT_EQ(2, red("i6"));
    EXPECT_EQ(1, red("i7"));
    EXPECT_EQ(2, red("i8"));
    EXPECT_EQ(1, red("i9"));
    EXPECT_EQ(3, int(s.styles->styleOf(s.doc->documentElement())->background.r));
    EXPECT_EQ(1u, querySelectorAll(s.doc->root(), *parseSelectors(":target")).size());
    EXPECT_TRUE(setTarget(s.doc->root(), ""));
    EXPECT_TRUE(querySelectorAll(s.doc->root(), *parseSelectors(":target")).empty());
}
