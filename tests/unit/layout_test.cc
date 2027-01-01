// Layout with fixed-width text, so positions are exact. Against a real browser, see
// scripts/xweb-compare.py.

#include <gtest/gtest.h>

#include <map>
#include <string>

#include "xweb/html_parser.h"
#include "xweb/forms.h"
#include "xweb/layout.h"
#include "xweb/picture.h"
#include "xweb/style.h"

using namespace fbx::xweb;

namespace {

class FixedText : public TextMeasurer {
public:
    float width(std::string_view s, const FontSpec& f) override {
        size_t chars = 0;
        for (char c : s)
            if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++chars;
        return static_cast<float>(chars) * f.size / 2;
    }
    float ascent(const FontSpec& f) override { return f.size * 0.75f; }
    float descent(const FontSpec& f) override { return f.size * 0.25f; }
};

class TestImages : public ImageSizes {
public:
    std::optional<std::pair<float, float>> imageSize(const std::string& src) override {
        if (src == "wide.png") return std::make_pair(200.0f, 100.0f);
        if (src == "column.png") return std::make_pair(1.0f, 30.0f);
        if (src == "row.png") return std::make_pair(30.0f, 1.0f);
        if (src == "tile.png") return std::make_pair(10.0f, 10.0f);
        return std::nullopt;
    }
};

struct Result {
    std::unique_ptr<Document> doc;
    std::unique_ptr<StyledDocument> styles;
    PageLayout page;

    const ElementBox& box(const std::string& id) const {
        for (const auto& b : page.boxes)
            if (const std::string* v = b.node->attr("id"); v && *v == id) return b;
        static const ElementBox none;
        ADD_FAILURE() << "no box #" << id;
        return none;
    }
    std::vector<std::string> texts() const {
        std::vector<std::string> out;
        for (const auto& op : page.ops)
            if (op.kind == PaintKind::Text) out.push_back(op.text);
        return out;
    }
};

Result layout(const std::string& html, float width = 400, const char* slid = nullptr) {
    Result r;
    r.doc = parseHtml("<!doctype html><style>body{margin:0;font-size:10px;line-height:10px}</style>" + html);
    r.styles = std::make_unique<StyledDocument>(*r.doc, css::MediaContext{width, 300});
    FixedText text;
    TestImages images;
    FormState forms;
    if (slid)   // (that element, scrolled by a script)
        for (std::vector<const Node*> todo{r.doc->root()}; !todo.empty();) {
            const Node* n = todo.back();
            todo.pop_back();
            if (n->isElement() && n->attr("id") && *n->attr("id") == slid) forms.slid.insert(n);
            todo.insert(todo.end(), n->children.begin(), n->children.end());
        }
    r.page = layoutPage(*r.doc, *r.styles, text, &images, width, 300, &forms);
    return r;
}

}  // namespace

// A picture a pixel across repeated across is drawn stretched, once; one a pixel high repeated
// down, likewise. Others still tile.
TEST(Background, OnePixelRepeatsAreOneStretch) {
    const auto count = [](const PageLayout& page, const std::string& src, float* w = nullptr, float* h = nullptr) {
        int n = 0;
        for (const PaintOp& op : page.ops)
            if (op.kind == PaintKind::Image && op.text == src) {
                ++n;
                if (w) *w = op.w;
                if (h) *h = op.h;
            }
        return n;
    };
    float w = 0, h = 0;
    auto r = layout("<div style='height:30px;background:url(column.png) repeat-x'></div>");
    EXPECT_EQ(count(r.page, "column.png", &w, &h), 1);
    EXPECT_GE(w, 400);
    EXPECT_FLOAT_EQ(h, 30);
    r = layout("<div style='width:30px;height:200px;background:url(row.png) repeat-y'></div>");
    EXPECT_EQ(count(r.page, "row.png", &w, &h), 1);
    EXPECT_GE(h, 200);
    EXPECT_FLOAT_EQ(w, 30);
    r = layout("<div style='height:10px;background:url(tile.png) repeat-x'></div>");
    EXPECT_EQ(count(r.page, "tile.png"), 40);
    // Not repeated that way: as it was.
    r = layout("<div style='height:30px;background:url(column.png) no-repeat'></div>");
    EXPECT_EQ(count(r.page, "column.png", &w), 1);
    EXPECT_FLOAT_EQ(w, 1);
}

TEST(Block, StacksAndFillsWidth) {
    const auto r = layout("<div id=a style=height:10px></div><div id=b style=height:20px;padding:5px;border:1px;border-style:solid></div><div id=c>x</div>");
    EXPECT_FLOAT_EQ(r.box("a").w, 400);
    EXPECT_FLOAT_EQ(r.box("b").y, 10);
    EXPECT_FLOAT_EQ(r.box("b").h, 32);
    EXPECT_FLOAT_EQ(r.box("b").w, 400);
    EXPECT_FLOAT_EQ(r.box("c").y, 42);
    EXPECT_FLOAT_EQ(r.box("c").h, 10);
}

TEST(Block, MarginsCollapse) {
    const auto r = layout("<div id=a style='height:1px;margin-bottom:20px'></div><div id=b style='height:1px;margin-top:30px'></div>"
                          "<div style=margin-top:5px><div id=c style='margin-top:40px;height:1px'></div></div>"
                          "<div id=d style='margin:50px 0;height:0'></div><div id=e style='height:1px;margin-top:-10px'></div>");
    EXPECT_FLOAT_EQ(r.box("a").y, 0);
    EXPECT_FLOAT_EQ(r.box("b").y, 31);
    EXPECT_FLOAT_EQ(r.box("c").y, 72);
    EXPECT_FLOAT_EQ(r.box("e").y, 73 + 50 - 10);
}

TEST(Block, BordersAndPaddingStopCollapse) {
    const auto r = layout("<div id=p style=padding-top:1px><div id=c style='margin-top:10px;height:1px'></div></div>");
    EXPECT_FLOAT_EQ(r.box("p").y, 0);
    EXPECT_FLOAT_EQ(r.box("c").y, 11);
}

TEST(Block, WidthsAndAutoMargins) {
    const auto r = layout("<div id=a style='width:100px;margin:0 auto'></div><div id=b style='width:100px;margin-left:auto'></div>"
                          "<div id=c style='width:50%'></div><div id=d style='box-sizing:border-box;width:100px;padding:10px'></div>"
                          "<div id=e style='width:100px;max-width:50px'></div><div id=f style='width:10px;min-width:50px'></div><div id=g style='width:calc(50% - 10px)'></div>");
    EXPECT_FLOAT_EQ(r.box("a").x, 150);
    EXPECT_FLOAT_EQ(r.box("b").x, 300);
    EXPECT_FLOAT_EQ(r.box("c").w, 200);
    EXPECT_FLOAT_EQ(r.box("d").w, 100);
    EXPECT_FLOAT_EQ(r.box("e").w, 50);
    EXPECT_FLOAT_EQ(r.box("f").w, 50);
    EXPECT_FLOAT_EQ(r.box("g").w, 190);
}

TEST(Inline, WrapsAtSpacesAndCollapsesThem) {
    const auto r = layout("<div id=a style=width:50px>aaaa   bbbb\n\ncccc dddd eeee</div>");   // 5px per char: 10 chars a line
    EXPECT_EQ(r.texts(), (std::vector<std::string>{"aaaa bbbb", "cccc dddd", "eeee"}));
    EXPECT_FLOAT_EQ(r.box("a").h, 30);
}

TEST(Inline, LeadingAndTrailingSpaceGo) {
    const auto r = layout("<div>   a   </div><div> <b> b </b> <i> c </i> </div>");
    EXPECT_EQ(r.texts(), (std::vector<std::string>{"a", "b ", "c"}));
}

TEST(Inline, NoBreakAcrossElementsWithoutASpace) {
    const auto r = layout("<div style=width:20px>aaa<b>bbb</b></div>");
    EXPECT_EQ(r.texts(), (std::vector<std::string>{"aaa", "bbb"}));
    EXPECT_FLOAT_EQ(r.page.ops[0].y, r.page.ops[1].y);
}

TEST(Inline, BreaksAfterHyphensAndAroundCjk) {
    const auto r = layout("<div style=width:25px>well-known</div>");
    EXPECT_EQ(r.texts(), (std::vector<std::string>{"well-", "known"}));
    const auto cjk = layout("<div style=width:10px>\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E</div>");
    EXPECT_EQ(cjk.texts().size(), 2u);
}

TEST(Inline, WhiteSpaceModes) {
    EXPECT_EQ(layout("<pre style='margin:0;font:10px/10px monospace'>a  b\nc</pre>").texts(), (std::vector<std::string>{"a  b", "c"}));
    EXPECT_EQ(layout("<div style='white-space:nowrap;width:5px'>a b c</div>").texts(), (std::vector<std::string>{"a b c"}));
    EXPECT_EQ(layout("<div style=white-space:pre-line>a  b\nc</div>").texts(), (std::vector<std::string>{"a b", "c"}));
    EXPECT_EQ(layout("a<br>b<br><br>c").texts(), (std::vector<std::string>{"a", "b", "c"}));
    EXPECT_FLOAT_EQ(layout("<div id=a>a<br>b<br><br>c</div>").box("a").h, 40);
}

TEST(Inline, TextAlign) {
    const auto c = layout("<div style=text-align:center>aaaa</div>");
    EXPECT_FLOAT_EQ(c.page.ops[0].x, 190);
    const auto r = layout("<div style=text-align:right>aaaa</div>");
    EXPECT_FLOAT_EQ(r.page.ops[0].x, 380);
}

TEST(Inline, LineHeightCentresTheText) {
    const auto r = layout("<div id=a style=line-height:30px>a</div>");
    EXPECT_FLOAT_EQ(r.box("a").h, 30);
    EXPECT_FLOAT_EQ(r.page.ops[0].y, 10);   // 10px of box in a 30px line
}

TEST(InlineBlock, ShrinksAndSitsOnTheLine) {
    const auto r = layout("<div>aa<span id=b style='display:inline-block;padding:2px'>bbbb</span>cc</div>");
    EXPECT_FLOAT_EQ(r.box("b").x, 10);
    EXPECT_FLOAT_EQ(r.box("b").w, 24);
    EXPECT_EQ(r.texts().back(), "cc");
}

TEST(Replaced, Images) {
    const auto r = layout("<img id=a src=wide.png><img id=b src=wide.png width=100><img id=c src=wide.png style=max-width:50px>"
                          "<img id=d src=missing.png alt=hello><img id=e src=missing.png>");
    EXPECT_FLOAT_EQ(r.box("a").w, 200);
    EXPECT_FLOAT_EQ(r.box("a").h, 100);
    EXPECT_FLOAT_EQ(r.box("b").w, 100);
    EXPECT_FLOAT_EQ(r.box("b").h, 50);
    EXPECT_FLOAT_EQ(r.box("c").w, 50);
    EXPECT_FLOAT_EQ(r.box("c").h, 25);
    EXPECT_FLOAT_EQ(r.box("d").w, 25);
    EXPECT_FLOAT_EQ(r.box("e").w, 0);
    int images = 0;
    for (const auto& op : r.page.ops) images += op.kind == PaintKind::Image;
    EXPECT_EQ(images, 3);
}

TEST(Lists, CssCounters) {
    // inven.co.kr's ranking badges: counter-reset, counter-increment and counter() in
    // ::before; nested counters() with their scopes; other styles.
    const auto r = layout("<style>ol{list-style:none;counter-reset:n}li{counter-increment:n}li::before{content:counter(n) \"-\"}"
                          ".t{counter-reset:s}.t p::before{counter-increment:s;content:counters(s,\".\",lower-roman)}"
                          ".t .t{counter-reset:s 4}</style>"
                          "<ol><li>a<li>b</ol><div class=t><p>x</p><div class=t><p>y</p></div><p>z</p></div>");
    const auto t = r.texts();
    const std::vector<std::string> expected{"1-", "a", "2-", "b", "i", "x", "i.v", "y", "ii", "z"};
    EXPECT_EQ(t, expected);
}

TEST(Lists, Markers) {
    const auto r = layout("<ul><li>a<li>b</ul><ol start=4><li>c<li value=9>d<li>e</ol><ol style=list-style-type:upper-roman><li>f</ol><ul style=list-style:none><li>g</ul>");
    const auto t = r.texts();
    const std::vector<std::string> expected{"a", "b", "4.", "c", "9.", "d", "10.", "e", "I.", "f", "g"};
    EXPECT_EQ(t, expected);
    // Discs are drawn, round, as Blink draws them: not the • glyph, half their size.
    int discs = 0;
    for (const PaintOp& op : r.page.ops)
        if (op.kind == PaintKind::Rect && op.radius > 0 && op.w == op.h && op.radius == op.w / 2) ++discs;
    EXPECT_EQ(discs, 2);
}

TEST(Lists, MarkersSitOutsideTheBorderBoxAndTakeTheirOwnStyle) {
    // Outside the item's border box, whatever its padding (Chromium's); a ::marker's
    // content and colour (jquery.com's grey "●"), its end right against that edge.
    const auto r = layout("<style>.m li::marker{content:'*';color:red}</style>"
                          "<ul style=padding-left:40px><li id=p style=padding-left:30px>a</ul>"
                          "<ul class=m style=padding-left:40px><li id=q style=padding-left:12px>b</ul>");
    const auto p = r.box("p"), q = r.box("q");
    bool disc = false, star = false;
    for (const PaintOp& op : r.page.ops) {
        if (op.kind == PaintKind::Rect && op.radius > 0 && op.y < p.y + p.h) {
            disc = true;
            EXPECT_LT(op.x + op.w, p.x);
            EXPECT_GT(op.x + op.w, p.x - 12);
        }
        if (op.kind == PaintKind::Text && op.text == "*") {
            star = true;
            EXPECT_FLOAT_EQ(op.x + 5, q.x);   // (5px a character here)
            EXPECT_EQ(op.color, (Color{255, 0, 0, 255}));
        }
    }
    EXPECT_TRUE(disc);
    EXPECT_TRUE(star);
}

TEST(Positioned, OutOfFlow) {
    const auto r = layout("<div id=host style='position:relative;margin:10px;width:100px;height:100px'>"
                          "<div id=a style='position:absolute;left:5px;top:6px;width:7px;height:8px'></div>"
                          "<div id=b style='position:absolute;right:5px;bottom:6px;width:7px;height:8px'></div></div>"
                          "<div id=f style='position:fixed;left:1px;top:2px'></div><div id=c style=height:1px></div>"
                          "<div id=r style='position:relative;left:3px;top:4px;height:1px'></div>");
    EXPECT_FLOAT_EQ(r.box("a").x, 15);
    EXPECT_FLOAT_EQ(r.box("a").y, 16);
    EXPECT_FLOAT_EQ(r.box("b").x, 10 + 100 - 5 - 7);
    EXPECT_FLOAT_EQ(r.box("b").y, 10 + 100 - 6 - 8);
    EXPECT_FLOAT_EQ(r.box("f").x, 1);
    EXPECT_FLOAT_EQ(r.box("c").y, 120);   // the absolute ones took no room
    EXPECT_FLOAT_EQ(r.box("r").x, 3);
    EXPECT_FLOAT_EQ(r.box("r").y, 125);
}

TEST(Positioned, FixedOverlayAndFitContentDialog) {
    // A fixed `inset: 0` box with nothing in it is the viewport (an overlay, a ::backdrop);
    // an open <dialog> is as wide and tall as its content, centred between its offsets.
    const auto r = layout("<div id=o style='position:fixed;inset:0'></div>"
                          "<div id=p style='position:fixed;inset:0;width:fit-content;height:fit-content;margin:auto;padding:0'>xx</div>"
                          "<dialog id=d open>hello</dialog>");
    EXPECT_FLOAT_EQ(r.box("o").h, 300);
    EXPECT_FLOAT_EQ(r.box("o").w, 400);
    EXPECT_LT(r.box("p").w, 100);
    EXPECT_NEAR(r.box("p").x, (400 - r.box("p").w) / 2, 0.5);
    EXPECT_NEAR(r.box("p").y, (300 - r.box("p").h) / 2, 0.5);
    EXPECT_LT(r.box("d").w, 200);
    EXPECT_NEAR(r.box("d").x, (400 - r.box("d").w) / 2, 0.5);
}

TEST(Block, MinWidthFitContentBeatsMaxWidth) {
    // bbc.com's card grids: width 100%, a max-width under it, min-width: fit-content; the
    // minimum wins, so the box is as wide as its content (or the room).
    const auto r = layout("<div id=m style='width:100%;max-width:20px;min-width:fit-content'>aaaaaaaa bbbbbbbb</div>"
                          "<div id=n style='width:100%;max-width:20px;min-width:min-content'>aaaaaaaa bbbbbbbb</div>"
                          "<div id=w style='width:100%;max-width:20px;min-width:fit-content'>" + std::string(60, 'a') + " " + std::string(60, 'b') + "</div>");
    EXPECT_GT(r.box("m").w, 20);
    EXPECT_LT(r.box("m").w, 400);
    EXPECT_GT(r.box("n").w, 20);
    EXPECT_LT(r.box("n").w, r.box("m").w);
    EXPECT_FLOAT_EQ(r.box("w").w, 400);   // no wider than the room, but no narrower either
}

TEST(Block, MinMaxClampWithPercentages) {
    // cnn.com's sidebar track is max(340px, calc(33.33% - 24px)): worked out against the
    // base, not taken as its first argument.
    const auto r = layout("<div id=a style='width:max(50px, 50%)'></div><div id=b style='width:min(300px, 50%)'></div>"
                          "<div id=c style='width:min(100px, 50%)'></div><div id=d style='width:clamp(10px, 80%, 250px)'></div>"
                          "<div id=e style='display:grid;grid-template-columns:1fr max(50px, calc(50% - 20px))'><i></i><i id=t></i></div>");
    EXPECT_FLOAT_EQ(r.box("a").w, 200);
    EXPECT_FLOAT_EQ(r.box("b").w, 200);
    EXPECT_FLOAT_EQ(r.box("c").w, 100);
    EXPECT_FLOAT_EQ(r.box("d").w, 250);
    EXPECT_FLOAT_EQ(r.box("t").w, 180);
}

TEST(Forms, SelectWithoutAppearanceHasNoArrow) {
    // netflix.com's language menu: appearance: none and an icon of its own; a border or a
    // background alone keeps the arrow, as in Chrome.
    const auto r = layout("<select><option>a</option></select><select style='appearance:none'><option>b</option></select>"
                          "<select style='-webkit-appearance:none'><option>c</option></select>"
                          "<select style='border:1px solid red;background:white'><option>d</option></select>");
    int arrows = 0;
    for (const auto& op : r.page.ops)
        if (op.kind == PaintKind::Box && op.box->part == BoxPaint::Part::SelectArrow) ++arrows;
    EXPECT_EQ(arrows, 2);
}

TEST(Forms, SelectWithoutAppearanceIsAsWideAsItsWidestOption) {
    // rust-lang.org's language menu (appearance: none, an arrow of its own): no room for ours,
    // as in Chrome, or its nav wrapped a line; with its look it keeps the room.
    const auto r = layout("<select id=n style='padding:0;border:0'><option>English (en-US)</option><option>es</option></select><br>"
                          "<select id=a style='appearance:none;padding:0;border:0'><option>English (en-US)</option><option>es</option></select>");
    EXPECT_NEAR(r.box("n").w - r.box("a").w, 20, 0.5);
    EXPECT_NEAR(r.box("n").h - r.box("a").h, 2, 0.5);
}

TEST(Flex, PicturesWithPercentMaxWidthGiveWay) {
    // debian.org's two columns (flex: 1, basis 100%): a wide picture with max-width: 100%
    // in one doesn't make it wider than its twin (Chrome: none of it in the min-content);
    // in a table cell it still holds the cell open.
    const auto r = layout("<div style='display:flex;width:400px'><div id=a style='flex:1;flex-basis:100%'>a</div>"
                          "<div id=b style='flex:1;flex-basis:100%'><img src='wide.png' style='max-width:100%;height:auto' width=600 height=300></div></div>"
                          "<table style='width:10px'><tr><td id=c style='padding:0'><img src='wide.png' style='max-width:100%'></td></tr></table>");
    EXPECT_FLOAT_EQ(r.box("a").w, 200);
    EXPECT_FLOAT_EQ(r.box("b").w, 200);
    EXPECT_FLOAT_EQ(r.box("c").w, 200);
}

TEST(Block, BlockButtonsShrinkToFit) {
    // developer.mozilla.org's search: a display:flex <button> with margin: 0 auto is as wide
    // as its text, centred; with a width it has that.
    const auto r = layout("<button id=f style='display:flex;margin:0 auto;padding:0;border:0'>abc</button>"
                          "<button id=b style='display:block;padding:0;border:0'>abc</button>"
                          "<button id=w style='display:block;width:100%;padding:0;border:0'>abc</button>");
    EXPECT_LT(r.box("f").w, 100);
    EXPECT_NEAR(r.box("f").x, (400 - r.box("f").w) / 2, 0.5);
    EXPECT_LT(r.box("b").w, 100);
    EXPECT_FLOAT_EQ(r.box("b").x, 0);
    EXPECT_FLOAT_EQ(r.box("w").w, 400);
}

TEST(Forms, BlockInputHasOneFrame) {
    // twitch.tv's search: a display:flex <input> with its border an inset shadow; the
    // control inside its block drew that again, a second box around the text.
    for (const char* display : {"block", "flex", "inline-block"}) {
        const auto r = layout(std::string("<input style='display:") + display + ";box-shadow:inset 0 0 0 1px red;border:0;padding:6px 12px'>"
                              "<img src=wide.png style='display:block;box-shadow:inset 0 0 0 2px blue;border:1px solid'>");
        int insets = 0;
        for (const auto& op : r.page.ops)
            if (op.kind == PaintKind::Box && op.box->part == BoxPaint::Part::InsetShadow) ++insets;
        EXPECT_EQ(insets, 2) << display;
    }
}

TEST(Inline, RightToLeftStartsAtTheRight) {
    // dir="rtl": text-align: start is the right; an explicit left stays left; end, the left.
    const auto r = layout("<p id=a dir=rtl style=margin:0><span id=t>ab</span></p>"
                          "<p dir=rtl style='margin:0;text-align:left'><span id=l>ab</span></p>"
                          "<div dir=rtl><p style='margin:0;text-align:end'><span id=e>ab</span></p></div>"
                          "<p dir=rtl style='margin:0;direction:ltr'><span id=d>ab</span></p>");
    EXPECT_NEAR(r.box("t").x + r.box("t").w, 400, 0.5);
    EXPECT_FLOAT_EQ(r.box("l").x, 0);
    EXPECT_FLOAT_EQ(r.box("e").x, 0);
    EXPECT_FLOAT_EQ(r.box("d").x, 0);
}

TEST(Forms, InputTextAlign) {
    // inven.co.kr's search box: text-align: center puts the placeholder in the middle.
    const auto r = layout("<input style='width:200px;padding:0;border:0;text-align:center' placeholder=ab>"
                          "<input style='width:200px;padding:0;border:0;text-align:right;display:block' value=ab>");
    std::vector<const PaintOp*> texts;
    for (const auto& op : r.page.ops)
        if (op.kind == PaintKind::Text) texts.push_back(&op);
    ASSERT_EQ(texts.size(), 2u);
    EXPECT_NEAR(texts[0]->x + texts[0]->w / 2, 100, 0.5);
    EXPECT_NEAR(texts[1]->x + texts[1]->w, 200, 0.5);
}

TEST(Floats, PercentHeightOfADefiniteParent) {
    // ppomppu.co.kr's thumbnails: floats of height: 100% in a list 105px tall are 105px
    // (they were a line tall); in a parent of auto height, auto.
    const auto r = layout("<div style='height:105px'><div id=a style='float:left;width:10px;height:100%'>x</div>"
                          "<div id=b style='float:left;width:10px;height:50%;max-height:40%'>x</div></div>"
                          "<div><div id=c style='float:left;width:10px;height:100%'>x</div></div>");
    EXPECT_FLOAT_EQ(r.box("a").h, 105);
    EXPECT_FLOAT_EQ(r.box("b").h, 42);
    EXPECT_LT(r.box("c").h, 30);
}

TEST(Forms, InputTextCentredWhateverItsLineHeight) {
    // melon.com's search box: 40px tall, line-height 38px, 13px text: in the middle.
    const auto r = layout("<style>body{margin:0}</style><input style='height:40px;line-height:38px;font-size:13px;padding:0;border:0' value=ab>");
    const PaintOp* t = nullptr;
    for (const auto& op : r.page.ops)
        if (op.kind == PaintKind::Text) t = &op;
    ASSERT_TRUE(t);
    EXPECT_NEAR(t->y + t->h / 2, 20, 1);
}

TEST(Forms, PlaceholderTextAlign) {
    // inven.co.kr's search box now: only its ::placeholder is centred; typed text isn't.
    const auto r = layout("<style>input::placeholder{text-align:center}</style>"
                          "<input style='width:200px;padding:0;border:0' placeholder=ab>"
                          "<input style='width:200px;padding:0;border:0;display:block' placeholder=cd value=ef>");
    std::vector<const PaintOp*> texts;
    for (const auto& op : r.page.ops)
        if (op.kind == PaintKind::Text) texts.push_back(&op);
    ASSERT_EQ(texts.size(), 2u);
    EXPECT_NEAR(texts[0]->x + texts[0]->w / 2, 100, 0.5);
    EXPECT_EQ(texts[1]->text, "ef");
    EXPECT_NEAR(texts[1]->x, 0, 0.5);
}

TEST(Floats, AutoWidthFormattingContextNarrowsBesideFloat) {
    // coolenjoy.net: a one-line title (nowrap, overflow hidden) in a flex box beside a right
    // float stays beside it, narrowed, as in Chrome; a float as wide as the line pushes it down.
    const auto r = layout("<div style='width:300px'><div style='float:right;width:50px;height:10px'></div>"
                          "<div id=f style='overflow:hidden;white-space:nowrap'>" + std::string(80, 'x') + "</div></div>"
                          "<div style='width:300px'><div style='float:left;width:300px;height:10px'></div>"
                          "<div id=d style='overflow:hidden'>y</div></div>");
    EXPECT_FLOAT_EQ(r.box("f").y, 0);
    EXPECT_FLOAT_EQ(r.box("f").w, 250);
    EXPECT_GE(r.box("d").y, r.box("f").y + 10);
}

TEST(Flex, ShorthandWithOnlyABasisGrows) {
    // github.com's repository title (flex: 300px): the grow factor left out is 1, so the
    // Star and Fork buttons after it are at the right.
    const auto r = layout("<div style='display:flex;width:400px'><div id=a style='flex:100px;min-width:0'></div><div id=b style='width:60px'></div></div>"
                          "<div style='display:flex;width:400px'><div id=c style='flex:0 100px'></div><div id=d style='flex:25%'></div></div>");
    EXPECT_FLOAT_EQ(r.box("a").w, 340);
    EXPECT_FLOAT_EQ(r.box("b").x, 340);
    EXPECT_FLOAT_EQ(r.box("c").w, 100);
    EXPECT_FLOAT_EQ(r.box("d").w, 300);
}

TEST(Flex, ReverseMarginsAndAspectRatioItems) {
    // theverge.com's cards: row-reverse, a thumbnail with margin-left: 16px, a height and
    // aspect-ratio: 1 and nothing in it but an absolutely positioned picture.
    const auto r = layout("<div style='display:flex;flex-direction:row-reverse;width:300px'>"
                          "<div id=t style='height:50px;aspect-ratio:1;margin-left:16px;position:relative'><i style='position:absolute;inset:0'></i></div>"
                          "<div id=x>" + std::string(200, 'x') + " " + std::string(200, 'y') + "</div></div>"
                          "<div style='display:flex;flex-direction:row-reverse;width:300px'><div id=m style='width:20px;height:5px;margin-right:10px'></div></div>");
    EXPECT_FLOAT_EQ(r.box("t").w, 50);
    EXPECT_FLOAT_EQ(r.box("t").x, 250);   // flush right, its margin on the left
    EXPECT_FLOAT_EQ(r.box("m").x, 270);   // its margin-right between it and the right edge
}

TEST(Flex, MinWidthKeywordOnAZeroBasisItem) {
    // nixos.org's download buttons: flex: 0 and min-width: max-content keep their
    // content on one line, not wrapped to its narrowest; and height: 1lh is of the
    // element's own line-height, though it comes later in the rule.
    const auto r = layout("<div style='display:flex;width:400px'><div style='flex:1'></div>"
                          "<div id=a style='flex:0;width:100%;min-width:max-content'><i style='display:inline-block;width:50px'></i>"
                          "<i style='display:inline-block;width:50px'></i></div>"
                          "<div id=b style='flex:0;min-width:min-content'><i style='display:inline-block;width:30px'></i> "
                          "<i style='display:inline-block;width:30px'></i></div></div>"
                          "<div id=l style='height:1lh;font-size:10px;line-height:30px'></div>");
    EXPECT_FLOAT_EQ(r.box("a").w, 100);
    EXPECT_FLOAT_EQ(r.box("b").w, 30);
    EXPECT_FLOAT_EQ(r.box("l").h, 30);
}

TEST(Flex, AnInlineItemWithABlockInItKeepsItsPadding) {
    // matrix.org's menu: a <label> flex item with its arrow's <div> in it is a block of
    // its own, padded, not an inline made a block with no edges.
    const auto r = layout("<div style='display:flex'><label id=a style='padding:8px 20px'><a>F</a> <div>x</div></label>"
                          "<span id=b style='padding:0 10px;border-left:2px solid'><div style='width:30px'>y</div></span></div>");
    EXPECT_GT(r.box("a").w, 40.0f);   // its content and 20px padding each side
    EXPECT_FLOAT_EQ(r.box("b").x, r.box("a").x + r.box("a").w);
    EXPECT_FLOAT_EQ(r.box("b").w, 30 + 20 + 2);
}

TEST(Inline, ALineMayEndBeforeANowrapButton) {
    // nextcloud.com's cookie banner: two nowrap buttons, each width: 100% of their box.
    // The space between is their box's, which wraps; and measured at no width, their
    // percentage widths are as auto (their content's), not nothing.
    const auto r = layout("<div style='display:flex;width:300px'><div style='flex:1 1 400px'>x</div>"
                          "<div id=b><span id=p style='display:inline-block;width:100%;white-space:nowrap'><i style='display:inline-block;width:80px'></i></span> "
                          "<span id=q style='display:inline-block;width:100%;white-space:nowrap'><i style='display:inline-block;width:50px'></i></span></div></div>");
    EXPECT_FLOAT_EQ(r.box("b").w, 80);   // its widest button: no narrower
    EXPECT_FLOAT_EQ(r.box("q").x, r.box("p").x);
    EXPECT_GT(r.box("q").y, r.box("p").y);   // below the first
}

TEST(Values, EveryViewportUnit) {
    // matrix.org's "Try Matrix" button: padding-inline: clamp(1em, 3dvw, 2em).
    const auto r = layout("<style>body{margin:0}</style><div id=a style='width:10dvw'></div><div id=b style='width:10svw'></div>"
                          "<div id=c style='width:10lvi'></div><div id=d style='height:10dvb'></div><div id=e style='width:10dvmin'></div>"
                          "<span id=f style='display:inline-block;padding-inline:clamp(1em, 3dvw, 2em)'></span>",
                          1000);   // (the viewport's 300 high)
    EXPECT_FLOAT_EQ(r.box("a").w, 100);
    EXPECT_FLOAT_EQ(r.box("b").w, 100);
    EXPECT_FLOAT_EQ(r.box("c").w, 100);
    EXPECT_FLOAT_EQ(r.box("d").h, 30);
    EXPECT_FLOAT_EQ(r.box("e").w, 30);
    EXPECT_FLOAT_EQ(r.box("f").w, 40);   // 3dvw is 30, clamped to 2em (20) each side
}

TEST(Values, UnitsOfTheFont) {
    const auto r = layout("<style>html{font-size:20px}body{margin:0;font-size:10px}</style><div id=a style='width:3ic'></div><div id=b style='width:10cap'></div>"
                          "<div id=c style='width:10rex'></div><div id=d style='width:10rch'></div><div id=e style='width:calc(1ric + 1rcap)'></div>",
                          1000);
    EXPECT_FLOAT_EQ(r.box("a").w, 30);
    EXPECT_FLOAT_EQ(r.box("b").w, 70);
    EXPECT_FLOAT_EQ(r.box("c").w, 100);
    EXPECT_FLOAT_EQ(r.box("d").w, 100);
    EXPECT_FLOAT_EQ(r.box("e").w, 34);
}

TEST(Paint, AClipPathIsAStackingContext) {
    // opensuse.org's screenshot: an <img> with a clip-path after its frame's positioned
    // ::before goes over it, painted in turn with positioned boxes.
    const auto r = layout("<style>body{margin:0}.s{position:relative}.s::before{content:'';position:absolute;width:10px;height:10px;background:#f00}</style>"
                          "<div class=s><div style='width:10px;height:10px;background:#00f;clip-path:polygon(0 0,100% 0,100% 100%,0 100%)'></div></div>");
    int red = -1, blue = -1;
    for (size_t i = 0; i < r.page.ops.size(); ++i) {
        const PaintOp& op = r.page.ops[i];
        if (op.kind != PaintKind::Rect) continue;
        if (op.color == Color{255, 0, 0, 255}) red = static_cast<int>(i);
        if (op.color == Color{0, 0, 255, 255}) blue = static_cast<int>(i);
    }
    ASSERT_GE(red, 0);
    ASSERT_GE(blue, 0);
    EXPECT_GT(blue, red);
}

TEST(Paint, ClipPathShapesAreGroupsCutToThem) {
    // polygon(), circle() and ellipse(): the box drawn as a group, kept inside the shape
    // (of its border box, in page coordinates).
    const auto r = layout("<style>body{margin:0}div{width:100px;height:50px}</style>"
                          "<div style='clip-path:polygon(evenodd, 10% 0, 100% 0, 90% 100%, 0 100%)'></div>"
                          "<div style='clip-path:circle(10px at right 20%)'></div>"
                          "<div style='clip-path:ellipse(closest-side farthest-side at 30px 20px)'></div>"
                          "<div style='clip-path:polygon(1px 2px)'></div>");
    std::vector<const PaintOp*> groups;
    for (const PaintOp& op : r.page.ops)
        if (op.kind == PaintKind::TransformBegin) groups.push_back(&op);
    ASSERT_EQ(groups.size(), 3u);   // (a polygon of one point is none)
    ASSERT_TRUE(groups[0]->clip_shape);
    EXPECT_TRUE(groups[0]->clip_even_odd);
    const std::vector<Point>& poly = (*groups[0]->clip_shape)[0];
    ASSERT_EQ(poly.size(), 4u);
    EXPECT_FLOAT_EQ(poly[0].x, 10);
    EXPECT_FLOAT_EQ(poly[2].x, 90);
    EXPECT_FLOAT_EQ(poly[2].y, 50);
    // The circle: about (100, 60) with radius 10.
    float l = 1e9f, rgt = -1e9f, t = 1e9f, btm = -1e9f;
    for (const Point p : (*groups[1]->clip_shape)[0]) {
        l = std::min(l, p.x);
        rgt = std::max(rgt, p.x);
        t = std::min(t, p.y);
        btm = std::max(btm, p.y);
    }
    EXPECT_NEAR(l, 90, 0.5);
    EXPECT_NEAR(rgt, 110, 0.5);
    EXPECT_NEAR(t, 50, 0.5);
    EXPECT_NEAR(btm, 70, 0.5);
    // The ellipse: rx the nearer side (30 from the left), ry the farther (30 to the bottom).
    l = 1e9f, rgt = -1e9f, t = 1e9f, btm = -1e9f;
    for (const Point p : (*groups[2]->clip_shape)[0]) {
        l = std::min(l, p.x);
        rgt = std::max(rgt, p.x);
        t = std::min(t, p.y);
        btm = std::max(btm, p.y);
    }
    EXPECT_NEAR(l, 0, 0.5);
    EXPECT_NEAR(rgt, 60, 0.5);
    EXPECT_NEAR(t, 100 + 20 - 30, 0.5);
    EXPECT_NEAR(btm, 100 + 20 + 30, 0.5);
}

TEST(Paint, AnInlineStackingContextPaintsWithPositionedBoxes) {
    // opensuse.org: an <img> (or inline-block) with opacity or a clip-path after a positioned
    // ::before goes over it, in tree order, as a block would.
    const auto r = layout("<style>body{margin:0}.s{position:relative}.s::before{content:'';position:absolute;width:10px;height:10px;background:#f00}</style>"
                          "<div class=s><span style='display:inline-block;width:10px;height:10px;background:#00f;opacity:.5'></span></div>");
    int red = -1, blue = -1;
    for (size_t i = 0; i < r.page.ops.size(); ++i) {
        const PaintOp& op = r.page.ops[i];
        if (op.kind != PaintKind::Rect) continue;
        if (op.color.r == 255 && op.color.b == 0) red = static_cast<int>(i);
        if (op.color.b == 255 && op.color.r == 0) blue = static_cast<int>(i);
    }
    ASSERT_GE(red, 0);
    ASSERT_GE(blue, 0);
    EXPECT_GT(blue, red);
}

TEST(Flex, ClampedPercentGapInAShrinkToFitWidth) {
    // crystal-lang.org's menu: column-gap: clamp(1rem, 3%, 1.5rem) is 1rem while it's
    // measured (3% of nothing), not nothing at all, so the menu stays on one line.
    const auto r = layout("<div id=w style='display:inline-block'><div id=u style='display:flex;flex-wrap:wrap;column-gap:clamp(16px, 3%, 24px)'>"
                          "<i style='display:block;width:40px;height:10px'></i><i style='display:block;width:40px;height:10px'></i>"
                          "<i style='display:block;width:40px;height:10px'></i></div></div>"
                          "<div id=f style='display:flex;width:1000px;column-gap:clamp(16px, 3%, 24px)'><i style='width:10px'></i><i id=s style='width:10px'></i></div>");
    EXPECT_FLOAT_EQ(r.box("w").w, 152);   // three 40s and two 16px gaps
    EXPECT_FLOAT_EQ(r.box("u").h, 10);    // one line
    EXPECT_FLOAT_EQ(r.box("s").x, 34);    // 3% of 1000 is 30, clamped to 24
}

TEST(Inline, NoBreakBeforeEllipsisOrClosingPunctuation) {
    // joongang.co.kr: Korean breaks between syllables, but never before "…" or "。" nor after "「".
    for (const char* text : {"\xEA\xB0\x80\xEB\x82\x98\xE2\x80\xA6", "\xEA\xB0\x80\xEB\x82\x98\xE3\x80\x82", "\xE3\x80\x8C\xEA\xB0\x80\xEB\x82\x98"}) {
        const auto r = layout(std::string("<div style='width:1px'>") + text + "</div>");
        const auto t = r.texts();
        ASSERT_EQ(t.size(), 2u) << text;   // two pieces, the punctuation kept with its neighbour
    }
}

TEST(Flex, PictureWidthFromPercentHeight) {
    // etnews.com: a 200x100 picture, width: fit-content and height: 100% of a 50px flex box,
    // is 100 wide, centred (not its natural 200, which centred it 50px too far left).
    const auto r = layout("<a style='display:flex;justify-content:center;width:120px;height:50px;overflow:hidden'>"
                          "<img id=p src=wide.png style='width:fit-content;height:100%'></a>");
    EXPECT_FLOAT_EQ(r.box("p").w, 100);
    EXPECT_FLOAT_EQ(r.box("p").x, 10);
}

TEST(Flex, HiddenLabelLeavesTheDotItsWidth) {
    // kbs.co.kr's carousel dots: a 16px flex link whose label is pushed off with
    // text-indent: -1000em, and a 12px ::after; the label's run takes no room.
    const auto r = layout("<style>a{display:flex;width:16px;height:16px;text-indent:-1000em}a::after{content:'';display:block;width:12px;height:12px;background:red}</style>"
                          "<a id=a>some label words</a>");
    float dot = -1;
    for (const auto& op : r.page.ops)
        if (op.kind == PaintKind::Rect && op.color.r == 255 && op.color.g == 0) dot = op.w;
    EXPECT_FLOAT_EQ(dot, 12);
}

TEST(Paint, BackgroundsBordersLinksAndCanvas) {
    const auto r = layout("<style>body{background:#00f}</style><div style='background:red;height:5px'></div><p><a href=/x>go</a></p>");
    EXPECT_EQ(r.page.canvas, (Color{0, 0, 255, 255}));
    ASSERT_FALSE(r.page.links.empty());
    EXPECT_EQ(r.page.links[0].href, "/x");
    EXPECT_FLOAT_EQ(r.page.links[0].w, 10);
    bool red = false, underline = false;
    for (const auto& op : r.page.ops) {
        if (op.kind != PaintKind::Rect) continue;
        red = red || op.color == Color{255, 0, 0, 255};
        underline = underline || (op.color == Color{0, 0, 238, 255} && op.w == 10);
    }
    EXPECT_TRUE(red);
    EXPECT_TRUE(underline);
}

TEST(Paint, HiddenAndOpacity) {
    const auto r = layout("<div style=visibility:hidden>gone</div><div id=a style=opacity:.5>half</div><div style=display:none>none</div>");
    EXPECT_EQ(r.texts(), (std::vector<std::string>{"half"}));
    EXPECT_EQ(r.page.ops.back().color.a, 128);
    EXPECT_FLOAT_EQ(r.box("a").y, 10);
}

TEST(Page, GrowsWithContentAndKeepsTheTitle) {
    const auto r = layout("<title> T </title><div style=height:5000px></div>");
    EXPECT_FLOAT_EQ(r.page.height, 5000);
    EXPECT_EQ(r.page.title, " T ");
    EXPECT_FLOAT_EQ(layout("x").page.height, 300);
}

TEST(Floats, TextWrapsAroundThem) {
    const auto r = layout("<div style=width:100px><div id=f style='float:left;width:50px;height:15px'></div>aaaaaaaaaa bbbbbbbbbb cccccccccc</div>");
    // 5px a character: ten fit beside the float's 50px, then the float ends at 15px.
    ASSERT_GE(r.page.ops.size(), 2u);
    EXPECT_FLOAT_EQ(r.box("f").x, 0);
    float first_x = -1;
    for (const auto& op : r.page.ops)
        if (op.kind == PaintKind::Text && first_x < 0) first_x = op.x;
    EXPECT_FLOAT_EQ(first_x, 50);
}

TEST(Floats, SideBySideThenBelow) {
    const auto r = layout("<div style=width:100px><div id=a style='float:left;width:40px;height:10px'></div><div id=b style='float:left;width:40px;height:10px'></div>"
                          "<div id=c style='float:left;width:40px;height:10px'></div><div id=d style='float:right;width:10px;height:10px'></div></div>");
    EXPECT_FLOAT_EQ(r.box("b").x, 40);
    EXPECT_FLOAT_EQ(r.box("b").y, 0);
    EXPECT_FLOAT_EQ(r.box("c").x, 0);
    EXPECT_FLOAT_EQ(r.box("c").y, 10);
    EXPECT_FLOAT_EQ(r.box("d").x, 90);
}

TEST(Floats, ClearAndContainment) {
    const auto r = layout("<style>.cf::after{content:'';display:table;clear:both}</style>"
                          "<div id=none><div style='float:left;width:9px;height:30px'></div></div><div id=c style='clear:both;height:1px'></div>"
                          "<div id=fix class=cf><div style='float:left;width:9px;height:30px'></div></div>"
                          "<div id=ov style=overflow:hidden><div style='float:left;width:9px;height:30px'></div></div>");
    EXPECT_FLOAT_EQ(r.box("none").h, 0);   // a plain block doesn't contain its float
    EXPECT_FLOAT_EQ(r.box("c").y, 30);
    EXPECT_FLOAT_EQ(r.box("fix").h, 30);   // the clearfix does
    EXPECT_FLOAT_EQ(r.box("ov").h, 30);    // so does a new formatting context
}

TEST(Floats, NewFormattingContextsSitBeside) {
    const auto r = layout("<div style='float:left;width:100px;height:50px'></div><div id=b style='overflow:hidden;height:10px'></div>");
    EXPECT_FLOAT_EQ(r.box("b").x, 100);
    EXPECT_FLOAT_EQ(r.box("b").w, 300);
}

TEST(Tables, RowsColumnsAndSpacing) {
    const auto r = layout("<table style=border-spacing:2px><tr><td id=a style=padding:0>aa</td><td id=b style=padding:0>bbbb</td></tr>"
                          "<tr><td id=c style=padding:0>cccc</td><td id=d style=padding:0>b</td></tr></table>");
    EXPECT_FLOAT_EQ(r.box("a").w, 20);    // the column's widest: "cccc"
    EXPECT_FLOAT_EQ(r.box("b").x, 24);
    EXPECT_FLOAT_EQ(r.box("b").w, 20);
    EXPECT_FLOAT_EQ(r.box("c").y, 14);    // spacing, a 10px line, spacing
}

TEST(Tables, SpansAndWidths) {
    const auto r = layout("<table id=t style='width:200px;border-spacing:0'><tr><td id=s colspan=2 style=padding:0>x</td></tr><tr><td id=a style='padding:0;width:50%'>a</td><td id=b style=padding:0>b</td></tr></table>"
                          "<table style=border-spacing:0><tr><td id=r rowspan=2 style=padding:0>y</td><td style=padding:0>1</td></tr><tr><td id=n style=padding:0>2</td></tr></table>");
    EXPECT_FLOAT_EQ(r.box("t").w, 200);
    EXPECT_FLOAT_EQ(r.box("s").w, 200);
    EXPECT_FLOAT_EQ(r.box("a").w, 100);
    EXPECT_FLOAT_EQ(r.box("b").w, 100);
    EXPECT_FLOAT_EQ(r.box("r").h, 20);
}

TEST(Tables, MalformedTablesStillLayOut) {
    const auto r = layout("<div style=display:table-cell id=orphan>x</div><table><tr><td colspan=99999 rowspan=99999>y</td></tr></table><table></table><table><caption>c</caption></table>");
    EXPECT_FLOAT_EQ(r.box("orphan").h, 10);
}

TEST(Flex, GrowsAndJustifies) {
    const auto r = layout("<div style=display:flex><div id=a style=flex:1></div><div id=b style=flex:3></div></div>"
                          "<div style='display:flex;justify-content:space-between;width:100px'><i id=c style=width:10px></i><i id=d style=width:10px></i></div>"
                          "<div style='display:flex;justify-content:center;width:100px'><i id=e style=width:10px></i></div>");
    EXPECT_FLOAT_EQ(r.box("a").w, 100);
    EXPECT_FLOAT_EQ(r.box("b").x, 100);
    EXPECT_FLOAT_EQ(r.box("b").w, 300);
    EXPECT_FLOAT_EQ(r.box("d").x, 90);
    EXPECT_FLOAT_EQ(r.box("e").x, 45);
}

TEST(Flex, ColumnWrapsAtMaxHeight) {
    // donga.com: a column that wraps, of no height but a max-height, breaks its lines there
    // (it was one long column, the side column under the rest).
    const auto r = layout("<style>body{margin:0}</style><div style='display:flex;flex-flow:column wrap;align-items:flex-start;max-height:100px;width:300px'>"
                          "<div id=a style='height:60px;width:100px'></div><div id=b style='height:60px;width:100px'></div>"
                          "<div id=c style='height:30px;width:100px'></div></div>");
    EXPECT_FLOAT_EQ(r.box("a").x, 0);
    EXPECT_FLOAT_EQ(r.box("b").y, 0);
    EXPECT_GT(r.box("b").x, 99);
    EXPECT_FLOAT_EQ(r.box("c").x, r.box("b").x);
    EXPECT_FLOAT_EQ(r.box("c").y, 60);
}

TEST(Flex, ShrinksStretchesAndWraps) {
    const auto r = layout("<div style='display:flex;width:100px'><div id=a style='flex-basis:100px;min-width:0'></div><div id=b style='flex-basis:100px;flex-shrink:3;min-width:0'></div></div>"
                          "<div style='display:flex;height:40px'><div id=c></div></div>"
                          "<div style='display:flex;flex-wrap:wrap;width:50px'><div id=d style='width:30px;height:10px'></div><div id=e style='width:30px;height:10px'></div></div>"
                          "<div style='display:flex;flex-direction:column;height:30px'><div id=f style=flex:1></div><div id=g style=height:10px></div></div>");
    EXPECT_FLOAT_EQ(r.box("a").w, 75);
    EXPECT_FLOAT_EQ(r.box("b").w, 25);
    EXPECT_FLOAT_EQ(r.box("c").h, 40);
    EXPECT_FLOAT_EQ(r.box("e").x, 0);
    EXPECT_FLOAT_EQ(r.box("e").y - r.box("d").y, 10);
    EXPECT_FLOAT_EQ(r.box("f").h, 20);
}

TEST(Generated, BeforeAndAfter) {
    const auto r = layout("<style>#a::before{content:'x'}#a::after{content:attr(data-v)}#b::before{content:none}#c::before{color:red}</style>"
                          "<div id=a data-v=y>m</div><div id=b>n</div><div id=c>o</div>");
    EXPECT_EQ(r.texts(), (std::vector<std::string>{"x", "m", "y", "n", "o"}));
}

TEST(Clip, OverflowHiddenWrapsItsContent) {
    const auto r = layout("<div style='overflow:hidden;height:10px'>x</div>");
    int begins = 0, ends = 0;
    for (const auto& op : r.page.ops) {
        begins += op.kind == PaintKind::ClipBegin;
        ends += op.kind == PaintKind::ClipEnd;
    }
    EXPECT_EQ(begins, 1);
    EXPECT_EQ(ends, 1);
}

// The root's overflow is the viewport's (and the body's, the root's being visible): no
// clip at their own boxes (support.google.com: <html> absolute, 0 tall, overflow hidden).
TEST(Clip, RootAndBodyOverflowAreTheViewports) {
    for (const char* page : {"<html style='overflow:hidden;position:absolute;height:0'><body><div style='position:absolute;top:50px'>x</div>",
                             "<body style='overflow:hidden;height:0'><div>x</div>"}) {
        const auto r = layout(page);
        int begins = 0;
        for (const auto& op : r.page.ops) begins += op.kind == PaintKind::ClipBegin;
        EXPECT_EQ(begins, 0) << page;
        EXPECT_EQ(r.texts(), (std::vector<std::string>{"x"})) << page;
    }
    // (With the root's own overflow not visible, the body's is the body's.)
    const auto r = layout("<html style='overflow:hidden'><body style='overflow:hidden;height:0'><div>x</div>");
    int begins = 0;
    for (const auto& op : r.page.ops) begins += op.kind == PaintKind::ClipBegin;
    EXPECT_EQ(begins, 1);
}

TEST(Intrinsic, PercentWidthsDontExplodeMeasuring) {
    const auto r = layout("<div style=display:flex><nav id=n><img src=wide.png style=width:50%></nav><div id=m style=flex:1>x</div></div>");
    EXPECT_LE(r.box("n").w, 200);
}

TEST(Links, ABlockLinkIsClickableAllOver) {
    const auto r = layout("<a href=/x style='display:block;width:50px;height:20px'></a><a href=/y style='display:inline-block;width:30px;height:9px'></a>");
    ASSERT_GE(r.page.links.size(), 2u);
    EXPECT_EQ(r.page.links[0].href, "/x");
    EXPECT_FLOAT_EQ(r.page.links[0].w, 50);
    EXPECT_FLOAT_EQ(r.page.links[0].h, 20);
    EXPECT_EQ(r.page.links[1].href, "/y");
}

// Grid. Boxes against Chromium are in tests/pages/grid.html; these pin the rules down.

TEST(Grid, FixedFrAndGaps) {
    const auto r = layout("<!doctype html><style>body{margin:0}#g{display:grid;grid-template-columns:100px 1fr 3fr;gap:10px 20px;grid-auto-rows:30px}</style>"
                          "<div id=g><i id=a style=display:block>a</i><i id=b style=display:block>b</i><i id=c style=display:block>c</i><i id=d style=display:block>d</i></div>", 660);
    EXPECT_FLOAT_EQ(r.box("a").w, 100);
    EXPECT_FLOAT_EQ(r.box("b").x, 120);
    EXPECT_FLOAT_EQ(r.box("b").w, 130);
    EXPECT_FLOAT_EQ(r.box("c").x, 270);
    EXPECT_FLOAT_EQ(r.box("c").w, 390);
    EXPECT_FLOAT_EQ(r.box("d").y, 40);
    EXPECT_FLOAT_EQ(r.box("g").h, 70);
}

TEST(Grid, AnItemAcrossAFlexibleTrackDoesNotSizeIt) {
    // crystal-lang.org's header: icons across `minmax(0, min-content) 1fr` made that 1fr
    // their width, and the other 1fr nothing (everything under it 36px to the left).
    const auto r = layout("<div style='display:grid;width:1200px;grid-template-columns:1fr minmax(min-content, 1110px) minmax(0, min-content) 1fr;"
                          "grid-template-areas:\". m u u\" \". i i .\"'>"
                          "<div style=grid-area:m>m</div><div style='grid-area:u;display:flex;gap:16px;justify-self:end'>"
                          "<b style=display:block;width:20px;height:20px></b><b style=display:block;width:20px;height:20px></b>"
                          "<b style=display:block;width:20px;height:20px></b></div><div id=i style=grid-area:i>i</div></div>", 1200);
    EXPECT_FLOAT_EQ(r.box("i").x, 45);
    EXPECT_FLOAT_EQ(r.box("i").w, 1110);
}

TEST(Grid, ClampPlusALengthResolvesAgainstTheWidth) {
    // calc(5px + clamp(1rem, 3%, 1.5rem)): its minimum, 16px, at 300px (was 3% of it).
    const auto r = layout("<div style=width:300px><span id=p style='display:inline-block;padding:0 calc(5px + clamp(1rem, 3%, 1.5rem))'></span></div>");
    EXPECT_FLOAT_EQ(r.box("p").w, 42);
}

TEST(Grid, ColumnSubgridTakesItsGridsColumns) {
    // libreoffice.org: everything on the page's columns through `grid-template-columns:
    // subgrid`, and a named span past the explicit grid (`1 / span fr`) crossing them all.
    const auto r = layout("<div style='display:grid;width:600px;grid-template-columns:[full-start] 50px [col-start] 1fr 1fr [col-end] 50px [full-end];column-gap:20px'>"
                          "<div style='grid-column:full;display:grid;grid-template-columns:subgrid'><div id=c style=grid-column:col>c</div>"
                          "<div id=s style='grid-column:2 / span 1'>s</div></div></div>"
                          "<div style='display:grid;width:300px;grid-template-columns:auto 1fr'><p id=h style='grid-column:1 / span fr;margin:0'>h</p></div>");
    EXPECT_FLOAT_EQ(r.box("c").x, 70);
    EXPECT_FLOAT_EQ(r.box("c").w, 460);
    EXPECT_FLOAT_EQ(r.box("s").x, 70);
    EXPECT_FLOAT_EQ(r.box("s").w, 220);
    EXPECT_FLOAT_EQ(r.box("h").w, 300);
}

TEST(Grid, WhatsInASubgridSizesItsGridsColumns) {
    // A subgrid's items ask of the columns they sit in, its padding added at its edges.
    const auto r = layout("<div style='display:grid;width:600px;grid-template-columns:auto auto 1fr'>"
                          "<div style='grid-column:1 / 3;display:grid;grid-template-columns:subgrid;padding:0 6px'>"
                          "<span id=a style='display:block;width:50px'></span><span id=b style='display:block;width:120px'></span></div>"
                          "<div id=c style=grid-column:3>c</div></div>");
    EXPECT_FLOAT_EQ(r.box("a").x, 6);
    EXPECT_FLOAT_EQ(r.box("b").x, 56);
    EXPECT_FLOAT_EQ(r.box("c").x, 182);
}

TEST(Table, BaselineCellsLineUpTheirFirstLines) {
    // nginx.org's news: the date padded down 12px, the item's text (in a <p>) level with it.
    const auto r = layout("<style>td{vertical-align:baseline;padding:0;font:16px/20px sans-serif}p{margin:0}</style>"
                          "<table style=border-spacing:0><tr><td id=d style=padding-top:12px>date</td><td id=c><p id=p>text</p></td></tr></table>");
    EXPECT_FLOAT_EQ(r.box("p").y, r.box("d").y + 12);
    EXPECT_FLOAT_EQ(r.box("c").h, r.box("d").h);
}

TEST(Table, SpareWidthGoesToPercentColumnsWithNoAutoOnes) {
    // inkscape.org's `width: 1%` cards in a full-width table; a 600px table's 10% and 20%.
    const auto r = layout("<table style='width:600px;border-spacing:0'><tr><td id=a style='width:10%;padding:0'>a</td><td id=b style='width:20%;padding:0'>b</td></tr></table>");
    EXPECT_NEAR(r.box("a").w, 200, 0.5f);
    EXPECT_NEAR(r.box("b").w, 400, 0.5f);
}

TEST(Positioned, ShrinkToFitInItsContainingBlockNotItsParent) {
    // edaily.co.kr's date, absolutely positioned in a 0px wide wrapper: a word a line.
    const auto r = layout("<div style='position:relative;width:500px'><div style=width:0><div id=d style='position:absolute;left:10px'>aa bb cc</div></div></div>");
    EXPECT_GT(r.box("d").w, 30);
    EXPECT_LT(r.box("d").h, 25);
}

TEST(Inline, AnInlineBlockEndingInATableSitsOnItsBottomEdge) {
    // gimp.org's title: rows of a table, in an inline-block beside "GIMP". A table's lines
    // aren't the inline-block's: the line before it, else its bottom edge, is its baseline.
    const auto r = layout("<div id=l style='font-size:10px;line-height:10px'>x<span id=ib style=display:inline-block><span style=display:table-row>a</span><span style=display:table-row>b</span></span></div>");
    EXPECT_FLOAT_EQ(r.box("ib").y + r.box("ib").h, r.box("l").y + r.box("l").h - (r.box("l").h - r.box("ib").h));
}

TEST(Grid, NamedAreasPlaceItems) {
    const auto r = layout("<!doctype html><style>body{margin:0}#g{display:grid;grid-template:'h h' 10px 'n m' 20px / 50px 1fr}"
                          "#m{grid-area:m}#h{grid-area:h}#n{grid-area:n}</style><div id=g><div id=m></div><div id=n></div><div id=h></div></div>", 300);
    EXPECT_FLOAT_EQ(r.box("h").w, 300);
    EXPECT_FLOAT_EQ(r.box("n").y, 10);
    EXPECT_FLOAT_EQ(r.box("n").w, 50);
    EXPECT_FLOAT_EQ(r.box("m").x, 50);
    EXPECT_FLOAT_EQ(r.box("m").h, 20);
}

TEST(Grid, AutoFillAndAutoFit) {
    const std::string kids = "<div id=a></div><div id=b></div>";
    auto r = layout("<!doctype html><style>body{margin:0}#g{display:grid;grid-template-columns:repeat(auto-fill,minmax(100px,1fr))}</style><div id=g>" + kids + "</div>", 450);
    EXPECT_FLOAT_EQ(r.box("a").w, 112.5f);   // four tracks
    r = layout("<!doctype html><style>body{margin:0}#g{display:grid;grid-template-columns:repeat(auto-fit,minmax(100px,1fr))}</style><div id=g>" + kids + "</div>", 450);
    EXPECT_FLOAT_EQ(r.box("a").w, 225);      // the empty ones collapse
}

TEST(Grid, ItemsAreAlignedInTheirAreas) {
    const auto r = layout("<!doctype html><style>body{margin:0}#g{display:grid;grid-template-columns:100px;grid-template-rows:100px}"
                          "#a{width:20px;height:10px;justify-self:end;align-self:center}</style><div id=g><div id=a></div></div>", 300);
    EXPECT_FLOAT_EQ(r.box("a").x, 80);
    EXPECT_FLOAT_EQ(r.box("a").y, 45);
}

TEST(Grid, AnInvalidTemplateIsIgnored) {
    // "b" isn't a rectangle, so the whole declaration goes, as if it weren't there.
    const auto r = layout("<!doctype html><style>body{margin:0}#g{display:grid;grid-template-areas:'a b' 'b b'}</style><div id=g><div id=a style=height:5px></div><div id=c style=height:5px></div></div>", 300);
    EXPECT_FLOAT_EQ(r.box("c").y, 5);
    EXPECT_FLOAT_EQ(r.box("c").w, 300);
}

TEST(Width, ContentKeywords) {
    const auto r = layout("<!doctype html><style>body{margin:0;font-size:10px}div{margin:auto}</style>"
                          "<div id=a style=width:max-content>aaaa bbbb</div><div id=b style=width:min-content>aaaa bbbb</div><div id=c style=width:fit-content>aaaa bbbb</div>", 300);
    EXPECT_FLOAT_EQ(r.box("a").w, 45);
    EXPECT_FLOAT_EQ(r.box("b").w, 20);
    EXPECT_FLOAT_EQ(r.box("c").w, 45);
    EXPECT_FLOAT_EQ(r.box("c").x, 127.5f);   // centred, as it has a width of its own
}

TEST(Contents, ChildrenTakeItsPlace) {
    const auto r = layout("<!doctype html><style>body{margin:0}#g{display:grid;grid-template-columns:100px 100px}</style>"
                          "<div id=g><section style='display:contents;border:9px solid'><div id=a></div><div style=display:contents><div id=b></div></div></section></div>", 400);
    EXPECT_FLOAT_EQ(r.box("a").x, 0);
    EXPECT_FLOAT_EQ(r.box("a").w, 100);
    EXPECT_FLOAT_EQ(r.box("b").x, 100);
}

TEST(Contents, HasNoBoxButPassesOnItsStyle) {
    const auto r = layout("<!doctype html><body style=margin:0><div id=a style='display:contents;font-size:20px'><p id=b style=margin:0>x</p></div>", 400);
    for (const auto& b : r.page.boxes) {
        const std::string* id = b.node->attr("id");
        EXPECT_FALSE(id && *id == "a");
    }
    EXPECT_FLOAT_EQ(r.box("b").w, 400);
}

TEST(ShadowDom, ComposedTreeScopedStylesAndSlots) {
    const auto r = layout(R"(<style>p { height: 99px } .outer { height: 3px } x-card { display: block } .light { width: 50px }</style>
        <x-card id=card><template shadowrootmode=open>
          <style>:host { width: 300px; padding: 1px } p { height: 20px; margin: 0 } .inner { height: 5px }
                 ::slotted(span) { display: block; width: 77px; height: 7px } slot[name=title] { color: red }</style>
          <p id=sp>shadow</p><div id=si class=inner></div><slot name=title></slot><slot></slot></template>
          <span id=title slot=title></span><span id=light class=light></span><em id=unslotted slot=nowhere>gone</em></x-card>
        <p id=outer class=outer></p>)");
    // :host gave the host its size; the document's p rule didn't reach into the shadow tree.
    EXPECT_FLOAT_EQ(r.box("card").w, 302);
    EXPECT_FLOAT_EQ(r.box("sp").h, 20);
    EXPECT_FLOAT_EQ(r.box("si").y, 21);
    // ::slotted() styled the slotted spans; the document's own rule wins over it.
    EXPECT_FLOAT_EQ(r.box("title").w, 77);
    EXPECT_FLOAT_EQ(r.box("title").y, 26);
    EXPECT_FLOAT_EQ(r.box("light").w, 50);
    EXPECT_FLOAT_EQ(r.box("light").y, 33);
    // A child no slot takes isn't rendered; the shadow tree's p rule didn't leak out.
    for (const auto& b : r.page.boxes) EXPECT_FALSE(b.node->attr("id") && *b.node->attr("id") == "unslotted");
    EXPECT_FLOAT_EQ(r.box("outer").h, 3);
}

// A flex row sized to its content counts its gaps: without them its items shrank to
// fit, and one with overflow hidden lost the end of its text.
TEST(Flex, ContentSizedRowCountsItsGaps) {
    const auto r = layout("<div style=display:flex><div id=row style='display:flex;gap:8px'>"
                          "<div id=a style='min-width:0;overflow:hidden'>abcd</div><div id=b>efgh</div></div></div>");
    EXPECT_FLOAT_EQ(r.box("row").w, 48);
    EXPECT_FLOAT_EQ(r.box("a").w, 20);
    EXPECT_FLOAT_EQ(r.box("b").x, 28);
}

// text-overflow: ellipsis ends a clipped line in "…" (in the block's font), keeping
// the characters that fit with it; clip, the default, keeps the text as it is.
TEST(Inline, TextOverflowEllipsis) {
    const std::string style = "width:50px;white-space:nowrap;overflow:hidden";
    auto r = layout("<div style='" + style + ";text-overflow:ellipsis'>abcdefghijklmnop</div>");
    EXPECT_EQ(r.texts(), (std::vector<std::string>{"abcdefghi", "…"}));
    r = layout("<div style='" + style + ";text-overflow:ellipsis'>ab cd <b>efgh ijkl</b></div>");
    EXPECT_EQ(r.texts(), (std::vector<std::string>{"ab cd ", "efg", "…"}));
    r = layout("<div style='" + style + ";text-overflow:ellipsis'>short</div>");
    EXPECT_EQ(r.texts(), (std::vector<std::string>{"short"}));
    r = layout("<div style='" + style + "'>abcdefghijklmnop</div>");
    EXPECT_EQ(r.texts(), (std::vector<std::string>{"abcdefghijklmnop"}));
}

// Buttons are border-box, as in other browsers: a width is the whole button's.
TEST(Forms, ButtonsAreBorderBox) {
    const auto r = layout("<button id=b style='width:100px;height:30px'>x</button><input id=i type=submit style=width:80px>");
    EXPECT_FLOAT_EQ(r.box("b").w, 100);
    EXPECT_FLOAT_EQ(r.box("b").h, 30);
    EXPECT_FLOAT_EQ(r.box("i").w, 80);
}

TEST(Paint, TranslateMovesTheBoxAsPainted) {
    const auto r = layout(
        "<style>body{margin:0}</style>"
        "<div id=a style='width:100px;height:40px;transform:translate(10px,-50%)'></div>"
        "<div id=b style='width:50px;height:20px;transform:translateY(calc(5px + 10%)) translateX(-100%)'></div>"
        "<div id=c style='width:50px;height:20px;translate:4px 6px'></div>"
        "<div style='position:relative'><span id=d style='position:absolute;left:0;top:0;width:8px;height:8px;"
        "transform:matrix(1,0,0,1,3,7)'></span></div>");
    EXPECT_FLOAT_EQ(r.box("a").x, 10);
    EXPECT_FLOAT_EQ(r.box("a").y, -20);
    EXPECT_FLOAT_EQ(r.box("b").x, -50);
    EXPECT_FLOAT_EQ(r.box("b").y, 40 + 7);
    EXPECT_FLOAT_EQ(r.box("c").x, 4);
    EXPECT_FLOAT_EQ(r.box("c").y, 60 + 6);
    EXPECT_FLOAT_EQ(r.box("d").x, 3);
    EXPECT_FLOAT_EQ(r.box("d").y, 80 + 7);
}

TEST(Forms, BorderBoxInputsInFlexAndGridKeepTheirWidth) {
    const auto r = layout(
        "<style>*{box-sizing:border-box}body{margin:0;width:216px}input{width:100%;padding:5px 20px;border:1px solid}</style>"
        "<div style='display:grid;grid-template-columns:20px 1fr'><input id=g style='grid-column:1/-1'></div>"
        "<div style='display:flex'><input id=f></div>");
    EXPECT_FLOAT_EQ(r.box("g").x, 0);
    EXPECT_FLOAT_EQ(r.box("g").w, 216);
    EXPECT_FLOAT_EQ(r.box("f").w, 216);
}

TEST(Inline, DetailsShowsOnlyItsSummaryUntilOpen) {
    const auto closed = layout("<details><summary>Sum</summary><p>Body</p></details>");
    EXPECT_EQ(closed.texts(), (std::vector<std::string>{"\xE2\x96\xB6", "Sum"}));   // (▶, Chromium's size: see addChildren)
    const auto open = layout("<details open><summary>Sum</summary><p>Body</p></details>");
    EXPECT_EQ(open.texts(), (std::vector<std::string>{"\xE2\x96\xBC", "Sum", "Body"}));
    const auto own = layout("<style>summary::marker{content:'+ '}</style><details><summary>Sum</summary></details>");
    EXPECT_EQ(own.texts(), (std::vector<std::string>{"+ ", "Sum"}));   // (its ::marker's content in place of ▶)
    // A summary laid out as something else has no marker.
    const auto flex = layout("<details><summary style=display:flex>Sum</summary>x</details>");
    EXPECT_EQ(flex.texts(), (std::vector<std::string>{"Sum"}));
}

TEST(ShadowDom, PartRulesReachExposedElements) {
    const auto r = layout(R"(<style>x-b { display: block } .login::part(label) { width: 0; height: 0; overflow: hidden }
                                 x-b::part(icon box) { height: 9px } x-b::part(nope) { height: 50px }</style>
        <x-b id=host class=login><template shadowrootmode=open>
          <style>div { width: 40px; height: 4px }</style>
          <div id=label part=label>Log in</div><div id=icon part="box icon"></div><div id=plain></div></template></x-b>)");
    // The outer tree's ::part() rule beats the shadow tree's own.
    EXPECT_FLOAT_EQ(r.box("label").w, 0);
    EXPECT_FLOAT_EQ(r.box("label").h, 0);
    EXPECT_FLOAT_EQ(r.box("icon").h, 9);
    EXPECT_FLOAT_EQ(r.box("plain").h, 4);
}

// A clip around a transform isn't opened again inside it, where it would be scaled with
// it (toss.im's hero: a scaled box holding a scaled video, in an overflow: hidden box,
// was cut to the outer scale of that box).
// A box under a transform: its rectangle on the page through it (getBoundingClientRect),
// and as laid out (offsetWidth, getComputedStyle's width), which the transform doesn't change.
TEST(Paint, TransformedBoxesKeepTheirLaidOutSize) {
    const auto r = layout("<style>body{margin:0}</style><div id=a style='width:200px;height:100px;transform:scale(0.5);transform-origin:0 0'>"
                          "<div id=b style='width:100px;height:40px;margin-left:20px'></div></div>");
    const ElementBox& a = r.box("a");
    const ElementBox& b = r.box("b");
    EXPECT_FLOAT_EQ(a.w, 100);
    EXPECT_FLOAT_EQ(a.lw, 200);
    EXPECT_FLOAT_EQ(a.lh, 100);
    EXPECT_FLOAT_EQ(b.x, 10);
    EXPECT_FLOAT_EQ(b.w, 50);
    EXPECT_FLOAT_EQ(b.lx, 20);
    EXPECT_FLOAT_EQ(b.lw, 100);
    EXPECT_FLOAT_EQ(b.lh, 40);
}

// A filter's colour functions on all its element paints and what's in it: kbs.co.kr's dark
// icons made white with brightness(0) invert(1); only pictures had their filters.
TEST(Paint, FiltersColourWhatsInThem) {
    const auto r = layout("<style>body{margin:0}</style><div style='filter:brightness(0) invert(1)'>"
                          "<div style='width:10px;height:10px;background:#1e1f21'></div><span style='color:#336699'>x</span></div>"
                          "<div style='filter:grayscale(1)'><div style='width:10px;height:10px;background:#ff0000'></div></div>"
                          "<div style='width:10px;height:10px;background:#ff0000'></div>");
    std::vector<Color> rects, texts;
    for (const PaintOp& op : r.page.ops) {
        if (op.kind == PaintKind::Rect && op.w == 10) rects.push_back(op.color);
        if (op.kind == PaintKind::Text) texts.push_back(op.color);
    }
    ASSERT_EQ(rects.size(), 3u);
    EXPECT_EQ(rects[0], (Color{255, 255, 255, 255}));
    EXPECT_EQ(rects[1].r, rects[1].g);   // grey
    EXPECT_EQ(rects[1].g, rects[1].b);
    EXPECT_EQ(rects[2], (Color{255, 0, 0, 255}));   // not in a filter
    ASSERT_EQ(texts.size(), 1u);
    EXPECT_EQ(texts[0], (Color{255, 255, 255, 255}));
}

// filter: drop-shadow(): a group casting it, which is a stacking context (crystal-lang.org's
// hexagon, a z-index:-1 ::before, had gone under the header's background), its colours
// left alone.
TEST(Paint, ADropShadowIsAGroupAndAStackingContext) {
    const auto r = layout("<style>body{margin:0}</style><div style='background:#222;padding:10px'>"
                          "<a id=h style='position:relative;display:block;width:50px;height:20px;filter:drop-shadow(0 0 1px white)'>"
                          "<i style='position:absolute;inset:0;z-index:-1;background:#ff0000'></i></a></div>");
    const PaintOp* group = nullptr;
    size_t group_at = 0, header_at = 0, red_at = 0;
    for (size_t i = 0; i < r.page.ops.size(); ++i) {
        const PaintOp& op = r.page.ops[i];
        if (op.kind == PaintKind::TransformBegin && op.shadows && !group) { group = &op; group_at = i; }
        if (op.kind == PaintKind::Rect && op.color == (Color{0x22, 0x22, 0x22, 255})) header_at = i;
        if (op.kind == PaintKind::Rect && op.color == (Color{255, 0, 0, 255})) red_at = i;
    }
    ASSERT_TRUE(group);
    ASSERT_EQ(group->shadows->size(), 1u);
    EXPECT_FLOAT_EQ((*group->shadows)[0].amount, 1);
    EXPECT_GT(red_at, header_at);   // over the header's background, not under it
    EXPECT_GT(red_at, group_at);    // inside the group
}

// mask-image gradients on a box with things in it: a group kept by their alpha
// (wireshark.org's screenshot, faded in from the left), its own background not masked twice.
TEST(Paint, AGradientMaskIsAGroup) {
    const auto r = layout("<style>body{margin:0}</style><div id=m style='width:100px;height:50px;background:#00f;"
                          "mask-image:linear-gradient(to right, transparent, black)'><img style=width:10px;height:10px></div>");
    const PaintOp* group = nullptr;
    for (const PaintOp& op : r.page.ops)
        if (op.kind == PaintKind::TransformBegin && op.masks) group = &op;
    ASSERT_TRUE(group);
    EXPECT_EQ(group->masks->size(), 1u);
    EXPECT_FLOAT_EQ(group->w, 100);
}

// filter: blur() on a box (not a picture): a group carrying the blur, untransformed.
TEST(Paint, ABlurredBoxIsAGroup) {
    const auto r = layout("<style>body{margin:0}</style><div style='width:40px;height:20px;background:red;filter:blur(4px) blur(3px)'>a</div>"
                          "<img style='filter:blur(2px)' width=10 height=10>");
    int groups = 0;
    for (const PaintOp& op : r.page.ops)
        if (op.kind == PaintKind::TransformBegin) {
            ++groups;
            EXPECT_FLOAT_EQ(op.blur, 5);
            EXPECT_FLOAT_EQ(op.transform.a, 1);
            EXPECT_FLOAT_EQ(op.transform.e, 0);
        }
    EXPECT_EQ(groups, 1);   // (the picture blurs itself)
}

TEST(Paint, BackdropFilterGoesUnderTheBoxsBackground) {
    // pytorch.org's notice: white you can see through, over the page blurred.
    const auto r = layout("<style>body{margin:0}</style><p>text</p><div style='position:fixed;left:5px;top:6px;width:40px;height:20px;"
                          "border-radius:8px;background:#fffffff0;backdrop-filter:blur(4px) saturate(1.5)'></div><div style='backdrop-filter:none;height:9px;background:red'></div>");
    size_t at = 0, count = 0;
    for (size_t i = 0; i < r.page.ops.size(); ++i)
        if (r.page.ops[i].kind == PaintKind::Backdrop) at = i, ++count;
    ASSERT_EQ(count, 1u);
    const PaintOp& op = r.page.ops[at];
    EXPECT_FLOAT_EQ(op.x, 5);
    EXPECT_FLOAT_EQ(op.y, 6);
    ASSERT_TRUE(op.filter && op.clip_shape);
    EXPECT_EQ(op.filter->size(), 2u);
    ASSERT_LT(at + 1, r.page.ops.size());
    EXPECT_EQ(r.page.ops[at + 1].color.a, 0xf0);   // its own background next, over it
}

TEST(Paint, ClipsOutsideATransformStayOutside) {
    const auto r = layout("<style>body{margin:0}</style><div style='position:relative;width:600px;height:400px;overflow:hidden'>"
                          "<div style='position:absolute;left:0;top:0;width:960px;height:540px;transform:scale(0.75);transform-origin:0 0'>"
                          "<div style='height:100%;transform:scale(1.2);background:red'></div></div></div>");
    int transforms = 0;
    bool clip_inside = false;
    for (const PaintOp& op : r.page.ops) {
        if (op.kind == PaintKind::TransformBegin) ++transforms;
        else if (op.kind == PaintKind::TransformEnd) --transforms;
        else if (op.kind == PaintKind::ClipBegin && transforms > 0 && op.w == 600 && op.h == 400) clip_inside = true;
    }
    EXPECT_FALSE(clip_inside);
}

TEST(Paint, RotationsAndScalesWrapWhatTheyPaint) {
    const auto r = layout("<style>body{margin:0}</style><div style='width:40px;height:20px;background:red;transform:rotate(90deg) scale(2)'></div>"
                          "<div style='width:10px;height:10px;background:blue;transform-origin:0 0;scale:3'></div><div style='transform:none'></div>");
    std::vector<PaintKind> kinds;
    const PaintOp* first = nullptr;
    const PaintOp* second = nullptr;
    for (const PaintOp& op : r.page.ops) {
        if (op.kind == PaintKind::TransformBegin) (first ? second : first) = &op;
        if (op.kind == PaintKind::TransformBegin || op.kind == PaintKind::TransformEnd || op.kind == PaintKind::Rect) kinds.push_back(op.kind);
    }
    EXPECT_EQ(kinds, (std::vector<PaintKind>{PaintKind::TransformBegin, PaintKind::Rect, PaintKind::TransformEnd,
                                             PaintKind::TransformBegin, PaintKind::Rect, PaintKind::TransformEnd}));
    ASSERT_TRUE(first && second);
    // About the centre (20, 10): the box's right middle (40, 10) goes 40 below it.
    const Point p = first->transform.apply({40, 10});
    EXPECT_NEAR(p.x, 20, 1e-3);
    EXPECT_NEAR(p.y, 50, 1e-3);
    // About the top left (0, 20): three times as far from it.
    const Point q = second->transform.apply({10, 30});
    EXPECT_NEAR(q.x, 30, 1e-3);
    EXPECT_NEAR(q.y, 50, 1e-3);
}

TEST(Flex, MinWidthZeroLetsAnItemShrinkBelowItsContent) {
    const auto r = layout(
        "<style>body{margin:0}.row{display:flex;width:100px}</style>"
        "<div class=row><div id=z style='min-width:0;display:flex'><span style='white-space:nowrap;overflow:hidden'>aaaa bbbb cccc dddd eeee</span></div></div>"
        "<div class=row><div id=a style='display:flex'><span style='white-space:nowrap'>aaaa bbbb cccc dddd eeee</span></div></div>");
    EXPECT_FLOAT_EQ(r.box("z").w, 100);
    EXPECT_GT(r.box("a").w, 100);   // auto: no smaller than its content
}

TEST(Floats, WhitespaceInsideAFloatIsntAFloat) {
    // Text shares its element's style; the float's float: left isn't the text's. Counted
    // as floats, the blank runs around the <p> each painted the float's background again.
    for (const char* pos : {"float:left", "position:absolute"}) {
        const auto r = layout(std::string("<div><div style='") + pos + ";width:190px;height:40px;background:red'> <p></p> </div></div>");
        int reds = 0;
        for (const PaintOp& op : r.page.ops)
            if (op.kind == PaintKind::Rect && op.color.r == 255 && op.color.g == 0) ++reds;
        EXPECT_EQ(reds, 1) << pos;
    }
}

TEST(Flex, ColumnItemsKeepTheirContentHeightWhateverTheirBasis) {
    const auto r = layout("<style>body{margin:0}</style><div style='display:flex;flex-direction:column;min-height:100px'>"
                          "<main id=m style='flex:1'><div style='height:250px'></div></main><footer id=f style='height:20px'></footer></div>");
    EXPECT_FLOAT_EQ(r.box("m").h, 250);
    EXPECT_FLOAT_EQ(r.box("f").y, 250);
}

TEST(Positioned, APictureKeepsItsSizeBetweenItsOffsets) {
    // CSS 2.1 10.3.8 / 10.6.5: the right and bottom offsets give way (Reddit's blurred backdrops).
    const auto r = layout("<div style='position:relative;overflow:hidden;width:100px;height:50px'>"
                          "<img id=i src=wide.png style='position:absolute;top:0;bottom:0;left:0;right:0'>"
                          "<div id=d style='position:absolute;top:0;bottom:0;left:0;right:0'></div></div>");
    EXPECT_FLOAT_EQ(r.box("i").w, 200);
    EXPECT_FLOAT_EQ(r.box("i").h, 100);
    EXPECT_FLOAT_EQ(r.box("d").w, 100);
    EXPECT_FLOAT_EQ(r.box("d").h, 50);
}

TEST(Replaced, ObjectFitPlacesAndCropsThePicture) {
    // wide.png is 200x100.
    const auto r = layout("<img id=c src=wide.png style='width:100px;height:100px;object-fit:cover'>"
                          "<img id=t src=wide.png style='width:100px;height:100px;object-fit:contain;object-position:0 100%'>"
                          "<img id=n src=wide.png style='width:100px;height:50px;object-fit:none;object-position:left top'>");
    std::vector<PaintOp> images;
    for (const auto& op : r.page.ops)
        if (op.kind == PaintKind::Image) images.push_back(op);
    ASSERT_EQ(images.size(), 3u);
    // cover: fills the box, the middle half of the picture.
    EXPECT_FLOAT_EQ(images[0].w, 100);
    EXPECT_FLOAT_EQ(images[0].h, 100);
    EXPECT_FLOAT_EQ(images[0].u0, 0.25f);
    EXPECT_FLOAT_EQ(images[0].u1, 0.75f);
    // contain: 100x50, at the bottom.
    EXPECT_FLOAT_EQ(images[1].w, 100);
    EXPECT_FLOAT_EQ(images[1].h, 50);
    EXPECT_FLOAT_EQ(images[1].y - r.box("t").y, 50);
    EXPECT_FLOAT_EQ(images[1].u1, 1);
    // none: the picture's own size, its top-left 100x50.
    EXPECT_FLOAT_EQ(images[2].w, 100);
    EXPECT_FLOAT_EQ(images[2].u1, 0.5f);
    EXPECT_FLOAT_EQ(images[2].v1, 0.5f);
}

TEST(Replaced, AVideoShowsItsPosterAtItsSize) {
    const auto r = layout("<video id=v poster=wide.png></video>");
    EXPECT_FLOAT_EQ(r.box("v").w, 200);
    EXPECT_FLOAT_EQ(r.box("v").h, 100);
    bool drawn = false;
    for (const auto& op : r.page.ops)
        if (op.kind == PaintKind::Image && op.text == "wide.png") drawn = true;
    EXPECT_TRUE(drawn);
}

TEST(Inline, TopAndBottomAlignedBoxesSitAtTheLineEdges) {
    const auto r = layout("<div><img id=t src=wide.png style='width:20px;height:20px;vertical-align:top'>"
                          "<img id=big src=wide.png style='width:50px;height:50px;vertical-align:top'>"
                          "<img id=b src=wide.png style='width:20px;height:20px;vertical-align:bottom'></div>");
    EXPECT_FLOAT_EQ(r.box("t").y, 0);
    EXPECT_FLOAT_EQ(r.box("big").y, 0);
    EXPECT_FLOAT_EQ(r.box("b").y, 30);   // its bottom on the bottom of a line the 50px box made
}

TEST(Inline, TextBottomSitsOnTheParentsTextBottom) {
    // FixedText: ascent 7.5, descent 2.5 at 10px. Not the same as bottom.
    const auto r = layout("<div><img id=tb src=wide.png style='width:20px;height:20px;vertical-align:text-bottom'>"
                          "<img id=big src=wide.png style='width:40px;height:40px'></div>");
    EXPECT_FLOAT_EQ(r.box("big").y, 0);
    EXPECT_FLOAT_EQ(r.box("tb").y + 20, 40 + 2.5f);   // bottom edge: baseline (40) + descent
}

TEST(Positioned, NegativeZIndexGoesUnderTheContent) {
    const auto r = layout("<div style='position:fixed;z-index:5;width:100px;height:20px'>"
                          "<div id=bg style='position:absolute;top:0;left:0;right:0;bottom:0;z-index:-1;background:#00f'></div>"
                          "<div id=c>text</div></div>");
    int bg = -1, text = -1;
    for (size_t i = 0; i < r.page.ops.size(); ++i) {
        const auto& op = r.page.ops[i];
        if (op.kind == PaintKind::Rect && op.color.b == 255 && op.color.r == 0 && bg < 0) bg = static_cast<int>(i);
        if (op.kind == PaintKind::Text && op.text == "text") text = static_cast<int>(i);
    }
    ASSERT_GE(bg, 0);
    ASSERT_GE(text, 0);
    EXPECT_LT(bg, text);   // painted first: under
    // And the text's box is what's hit there, not the background's.
    const ElementBox* last = nullptr;
    for (const auto& b : r.page.boxes)
        if (b.x <= 5 && b.y <= 5 && b.x + b.w > 5 && b.y + b.h > 5) last = &b;
    ASSERT_NE(last, nullptr);
    ASSERT_TRUE(last->node->attr("id"));
    EXPECT_EQ(*last->node->attr("id"), "c");
}

// A transform only moving it (or will-change: transform) makes a stacking context too:
// a negative z-index image in a carousel list stays over the page's backgrounds.
TEST(Positioned, NegativeZIndexStaysInAMovedList) {
    for (const char* list : {"transform:translate3d(-10px,0,0)", "will-change:transform"}) {
        const auto r = layout(std::string("<div style='background:#fff'><div style='") + list +
                              "'><div style='position:relative;z-index:-1;height:20px;background:#00f'></div></div></div>");
        int white = -1, blue = -1;
        for (size_t i = 0; i < r.page.ops.size(); ++i) {
            const auto& op = r.page.ops[i];
            if (op.kind != PaintKind::Rect) continue;
            if (op.color.r == 255 && op.color.g == 255 && op.color.b == 255 && white < 0) white = static_cast<int>(i);
            if (op.color.b == 255 && op.color.r == 0) blue = static_cast<int>(i);
        }
        ASSERT_GE(white, 0) << list;
        ASSERT_GE(blue, 0) << list;
        EXPECT_LT(white, blue) << list;   // over the white
    }
}

// And with what's around it as 11st.co.kr has it: the list relative (painted with the
// positioned) or not, the picture's box inside a relative link that clips: still over the
// white of the positioned section around it.
TEST(Positioned, NegativeZIndexInANestedMovedList) {
    for (const char* list : {"position:relative;transform:translate3d(-10px,0,0)", "transform:translate(-10px,0)", "position:relative;opacity:.99"}) {
        const auto r = layout(std::string("<div style='position:relative;background:#fff'><div style='background:#fff;overflow:hidden;position:relative'><ul style='display:flex;margin:0;") +
                              list + "'><li style='display:block;width:50px'><a style='display:block;position:relative;overflow:hidden'>"
                                     "<div style='position:relative;z-index:-1;height:20px;background:#00f'></div></a></li></ul></div></div>");
        int white = -1, blue = -1;
        for (size_t i = 0; i < r.page.ops.size(); ++i) {
            const auto& op = r.page.ops[i];
            if (op.kind != PaintKind::Rect) continue;
            if (op.color.r == 255 && op.color.g == 255 && op.color.b == 255) white = static_cast<int>(i);
            if (op.color.b == 255 && op.color.r == 0) blue = static_cast<int>(i);
        }
        ASSERT_GE(white, 0) << list;
        ASSERT_GE(blue, 0) << list;
        EXPECT_LT(white, blue) << list;   // over both whites
    }
}

TEST(Positioned, APictureTakesItsZIndexsTurn) {
    // yes24.com's top banner: <a><img style='position:relative;z-index:5'></a> with an
    // absolute a::before at z-index 1 painting the banner's colour. The picture is over it.
    const auto r = layout("<style>a:before{content:'';position:absolute;left:0;top:0;width:300px;height:50px;background:#0f0;z-index:1}"
                          "img{position:relative;z-index:5}</style><div style=position:relative><a><img src=wide.png></a></div>");
    int green = -1, picture = -1;
    for (size_t i = 0; i < r.page.ops.size(); ++i) {
        const auto& op = r.page.ops[i];
        if (op.kind == PaintKind::Rect && op.color.g == 255 && op.color.r == 0) green = static_cast<int>(i);
        if (op.kind == PaintKind::Image && op.text == "wide.png") picture = static_cast<int>(i);
    }
    ASSERT_GE(green, 0);
    ASSERT_GE(picture, 0);
    EXPECT_LT(green, picture);
    // And one with a lower z-index than the ::before still goes under it.
    const auto under = layout("<style>a:before{content:'';position:absolute;left:0;top:0;width:300px;height:50px;background:#0f0;z-index:9}"
                              "img{position:relative;z-index:5}</style><div style=position:relative><a><img src=wide.png></a></div>");
    green = picture = -1;
    for (size_t i = 0; i < under.page.ops.size(); ++i) {
        const auto& op = under.page.ops[i];
        if (op.kind == PaintKind::Rect && op.color.g == 255 && op.color.r == 0) green = static_cast<int>(i);
        if (op.kind == PaintKind::Image && op.text == "wide.png") picture = static_cast<int>(i);
    }
    ASSERT_GE(green, 0);
    ASSERT_GE(picture, 0);
    EXPECT_GT(green, picture);
}

TEST(Positioned, ATransformedBoxStaysInItsContainingBlocksClip) {
    // The clip opens outside the box's transform: it isn't turned with it.
    const auto r = layout("<div style='position:relative;height:50px;overflow:hidden'>"
                          "<span style='position:absolute;width:100px;height:100px;background:#00f;transform:rotate(10deg)'></span></div>");
    int clip = -1, transform = -1, rect = -1;
    for (size_t i = 0; i < r.page.ops.size(); ++i) {
        const auto& op = r.page.ops[i];
        if (op.kind == PaintKind::ClipBegin && clip < 0) clip = static_cast<int>(i);
        if (op.kind == PaintKind::TransformBegin) transform = static_cast<int>(i);
        if (op.kind == PaintKind::Rect && op.color.b == 255 && op.color.r == 0) rect = static_cast<int>(i);
    }
    ASSERT_GE(clip, 0);
    ASSERT_GE(transform, 0);
    EXPECT_LT(clip, transform);
    EXPECT_LT(transform, rect);
}

TEST(Float, AShrinkToFitBoxHoldsItsInlinesAndARightFloatSideBySide) {
    // python.org's header: a floated box with a padded link (and its margin) and a
    // right float: as wide as all of it, the float on the link's line, not under it.
    const auto r = layout("<div id=c style=float:left><a id=a style='padding:0 12px;margin-right:8px'>ab</a>"
                          "<div id=f style='float:right;width:100px;height:10px'></div></div>");
    EXPECT_FLOAT_EQ(r.box("f").y, 0);
    EXPECT_FLOAT_EQ(r.box("c").w, r.box("a").w + 8 + 100);
}

TEST(Positioned, ARelativeBoxsPercentOffsetsAreOfItsParentsWidth) {
    // w3.org's full-width sections: width 100vw; left: 50%; margin-left: -50vw in a <main>
    // with padding: 50% of main's content width, so it starts at the page's edge.
    const auto r = layout("<div style='padding:0 50px'><div id=full style='position:relative;width:400px;left:50%;margin-left:-200px;height:10px'></div>"
                          "<div id=z style='position:relative;z-index:1;left:50%;height:10px;width:10px'></div></div>");
    EXPECT_FLOAT_EQ(r.box("full").x, 0);         // 50 + (-200) + 50% of 300
    EXPECT_FLOAT_EQ(r.box("z").x, 50 + 150);     // with a z-index too (painted in its turn)
}

TEST(Float, AClearfixAfterAFloatKeepsItsWidth) {
    // fmkorea.com's headings: a floated link, then h1::after { display: block; clear: both }.
    const auto r = layout("<style>.c:after{content:'';display:block;clear:both}</style>"
                          "<div id=outer style='float:left'><h1 id=h class=c style='float:left;margin:0'>"
                          "<a id=a style='float:left;width:80px;height:10px'></a></h1></div>");
    EXPECT_FLOAT_EQ(r.box("h").w, 80);
    EXPECT_FLOAT_EQ(r.box("outer").w, 80);
}

TEST(Float, AFormattingContextGoesBelowAFloatTooWideToBeBeside) {
    // weather.go.kr: tabs float:left;width:100% in a box whose margin collapses through,
    // then a display:flex row: below the tabs, not over them.
    const auto r = layout("<div style=width:300px><div id=p style='margin-top:17px;position:relative'><div id=f style='float:left;width:100%;height:50px'></div></div>"
                          "<div id=x style='display:flex;height:10px'><span style='width:40px'></span></div></div>");
    EXPECT_FLOAT_EQ(r.box("f").y, 17);
    EXPECT_FLOAT_EQ(r.box("x").y, 67);
}
TEST(Float, AFormattingContextGoesBelowFloatsInAClippingParent) {
    const auto r = layout("<div style='width:300px;overflow:hidden;position:relative'><div style='display:none'></div><div style='position:absolute'></div>"
                          "<div style='margin-top:17px;position:relative'><div style='position:absolute'></div><div><div id=f style='float:left;width:100%;height:50px'></div><div style='float:left;width:100%'></div></div></div>"
                          "<div id=x style='display:flex;padding:10px'><a style='width:40px'>t</a></div></div>");
    EXPECT_FLOAT_EQ(r.box("f").y, 17);
    EXPECT_FLOAT_EQ(r.box("x").y, 67);
}

TEST(Positioned, APositionedPictureMovesByItsOffsetsOnce) {
    // dcinside's login checkbox and every absolutely placed <img>: the picture inside the
    // element's block isn't positioned (or floated) a second time.
    const auto r = layout("<div style='position:relative;height:40px'><img id=i style='position:absolute;left:30px;top:5px;width:10px;height:10px'>"
                          "<input id=c type=checkbox style='position:absolute;left:60px;top:5px;margin:0;width:17px;height:17px'></div>"
                          "<fieldset id=f style='border:0;margin:0;padding:0'><div style='float:left;width:50px;height:30px'></div></fieldset>");
    EXPECT_FLOAT_EQ(r.box("i").x, 30);
    EXPECT_FLOAT_EQ(r.box("i").y, 5);
    EXPECT_FLOAT_EQ(r.box("c").x, 60);
    EXPECT_FLOAT_EQ(r.box("c").w, 17);
    EXPECT_FLOAT_EQ(r.box("f").h, 30);   // a fieldset holds its floats
}

TEST(Inline, WordBreakKeepAllAndBreakAll) {
    // Korean pages' body { word-break: keep-all }: a narrow box doesn't split a word.
    const auto keep = layout("<div id=d style='width:10px;word-break:keep-all'>\xEC\x8A\xA4\xED\x8F\xAC\xEC\xB8\xA0</div>");
    const auto normal = layout("<div id=d style='width:10px'>\xEC\x8A\xA4\xED\x8F\xAC\xEC\xB8\xA0</div>");
    EXPECT_LT(keep.box("d").h, normal.box("d").h);   // one line, not three
    const auto all = layout("<div id=d style='width:10px;word-break:break-all'>abcdef</div>");
    const auto plain = layout("<div id=d style='width:10px'>abcdef</div>");
    EXPECT_GT(all.box("d").h, plain.box("d").h);   // broken between letters
}

TEST(Paint, AGradientFadesWithItsBox) {
    const auto r = layout("<div style='opacity:0.5'><div style='width:10px;height:10px;background:linear-gradient(#f00,#00f)'></div></div>");
    const PaintOp* g = nullptr;
    for (const auto& op : r.page.ops)
        if (op.kind == PaintKind::Gradient) g = &op;
    ASSERT_NE(g, nullptr);
    ASSERT_FALSE(g->gradient->stops.empty());
    EXPECT_NEAR(g->gradient->stops.front().color.a, 128, 1);
}

TEST(InlineBlock, ShrinkToFitCountsFloatsBesideTextAndMinWidth) {
    // Daum's shortcuts: a floated item holding a link that has min-width, an icon floated
    // before its label, and a clearing ::after block.
    const auto r = layout("<style>a{display:block;padding:0 10px}a:after{content:'';display:block;clear:both}"
                          "i{float:left;width:30px;height:10px}</style>"
                          "<div id=f style='float:left'><a id=a><i></i> label</a></div>"
                          "<div id=g style='float:left'><a style='min-width:200px'><i></i> x</a></div>");
    const float label = r.box("a").w - 20;
    EXPECT_GT(label, 30 + 20);                 // the icon and the word, side by side
    EXPECT_FLOAT_EQ(r.box("f").w, label + 20);
    EXPECT_FLOAT_EQ(r.box("g").w, 220);       // min-width, and the padding outside it
}

TEST(Paint, ABlockPictureIsTranslatedOnce) {
    // Daum's thumbnails: a frame moved by half its size, the picture in it moved back.
    const auto r = layout("<div style='position:relative;width:160px;height:100px;margin:40px'>"
                          "<span style='position:absolute;top:0;left:0;right:0;bottom:0;transform:translate(50%,50%)'>"
                          "<img id=g width=160 height=100 style='position:absolute;top:0;left:0;transform:translate(-50%,-50%)'></span>"
                          "<img id=h width=20 height=20 style='display:block;transform:translateX(10px)'></div>");
    EXPECT_FLOAT_EQ(r.box("g").x, 40);
    EXPECT_FLOAT_EQ(r.box("g").y, 40);
    EXPECT_FLOAT_EQ(r.box("h").x, 50);
}

TEST(Paint, PositionedInsideAnAutoBoxGoesUnderALaterZIndex) {
    // Ruliweb: an absolute ad inside a z-index:auto wrapper, and the page's z-index:1 main.
    const auto r = layout("<div style='position:absolute;top:0;left:0;width:100px'><div style='position:absolute;top:0;left:0;width:50px;height:50px;background:#f00'></div></div>"
                          "<div style='position:relative;z-index:1;height:50px;background:#00f'></div>");
    int red = -1, blue = -1;
    for (size_t i = 0; i < r.page.ops.size(); ++i) {
        const auto& op = r.page.ops[i];
        if (op.kind == PaintKind::Rect && op.color.r == 255 && op.color.b == 0) red = static_cast<int>(i);
        if (op.kind == PaintKind::Rect && op.color.b == 255 && op.color.r == 0) blue = static_cast<int>(i);
    }
    ASSERT_GE(red, 0);
    ASSERT_GE(blue, 0);
    EXPECT_LT(red, blue);
}

TEST(Replaced, PictureSourcesAndSrcset) {
    // news.daum.net: <picture><source srcset type=webp><source srcset><img> with no src.
    auto doc = parseHtml("<picture><source srcset='a.avif' type='image/avif'><source srcset='w.webp' type='image/webp' media='(max-width: 100px)'>"
                         "<source srcset='b.jpg 1x, b2.jpg 2x'><img id=p></picture>"
                         "<img id=s srcset='s300.jpg 300w, s1400.jpg 1400w, s2000.jpg 2000w' src=s.jpg>"
                         "<img id=x srcset='lo.png, hi.png 2x'><img id=n src=n.png>");
    const auto byId = [&](const char* id) {
        std::vector<const Node*> todo{doc->root()};
        while (!todo.empty()) {
            const Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) return n;
            for (const Node* k : n->children) todo.push_back(k);
        }
        return static_cast<const Node*>(nullptr);
    };
    const css::MediaContext vp{1200, 800};
    EXPECT_EQ(imageSourceOf(byId("p"), vp).value_or(""), "b.jpg");      // no AVIF; media doesn't hold
    EXPECT_EQ(imageSourceOf(byId("s"), vp).value_or(""), "s1400.jpg");  // the narrowest at least the viewport
    EXPECT_EQ(imageSourceOf(byId("x"), vp).value_or(""), "lo.png");
    EXPECT_EQ(imageSourceOf(byId("n"), vp).value_or(""), "n.png");
}

TEST(Replaced, AnImageLoadingShowsNoAltText) {
    // Inflearn's carousel: every slide's alt text drawn on top of the others while the
    // pictures were on their way. Browsers show alt text only for a picture that failed.
    struct Loading : ImageSizes {
        std::optional<std::pair<float, float>> imageSize(const std::string&) override { return std::nullopt; }
        bool imageLoading(const std::string& src) override { return src == "coming.png"; }
    } images;
    auto doc = parseHtml("<img id=a src=coming.png alt='Slide one'><img id=b src=gone.png alt='Broken'>");
    StyledDocument styles(*doc, css::MediaContext{400, 300});
    FixedText measurer;
    const PageLayout r = layoutPage(*doc, styles, measurer, &images, 400, 300);
    std::string texts;
    for (const auto& op : r.ops)
        if (op.kind == PaintKind::Text) texts += op.text + "|";
    EXPECT_EQ(texts, "Broken|");
}

TEST(Replaced, AHiddenImageIsStillFetched) {
    // musinsa.com: each banner picture visibility:hidden until its load event.
    struct None : ImageSizes {
        std::optional<std::pair<float, float>> imageSize(const std::string&) override { return std::nullopt; }
    } images;
    auto doc = parseHtml("<img src=hidden.png style='visibility:hidden'><img src=shown.png>");
    StyledDocument styles(*doc, css::MediaContext{400, 300});
    FixedText measurer;
    const PageLayout r = layoutPage(*doc, styles, measurer, &images, 400, 300);
    EXPECT_NE(std::find(r.images_wanted.begin(), r.images_wanted.end(), "hidden.png"), r.images_wanted.end());
    EXPECT_NE(std::find(r.images_wanted.begin(), r.images_wanted.end(), "shown.png"), r.images_wanted.end());
}

TEST(Block, AspectRatioGivesAnAutoHeight) {
    const auto r = layout("<div id=a style='width:200px;aspect-ratio:4/3'></div><div id=b style='width:100px;aspect-ratio:2'></div>"
                          "<div id=c style='width:100px;height:30px;aspect-ratio:1'></div>"
                          "<div id=d style='width:100px;aspect-ratio:1;padding:10px;border:5px solid;box-sizing:border-box'></div>"
                          "<div style='display:flex;width:90px'><div id=f style='flex:1;aspect-ratio:3'></div></div>");
    EXPECT_FLOAT_EQ(r.box("a").h, 150);
    EXPECT_FLOAT_EQ(r.box("b").h, 50);
    EXPECT_FLOAT_EQ(r.box("c").h, 30);    // a height of its own wins
    EXPECT_FLOAT_EQ(r.box("d").h, 100);   // the border box is square
    EXPECT_FLOAT_EQ(r.box("f").h, 30);
}

TEST(Inline, AnInlineBlocksPercentHeightOfADefiniteBlock) {
    // musinsa.com's banner: an inline-flex height:100% in an absolutely placed figure.
    const auto r = layout("<div style='position:relative;width:100px;height:80px'><div style='position:absolute;inset:0'>"
                          "<div id=i style='display:inline-flex;width:100%;height:100%'></div></div></div>");
    EXPECT_FLOAT_EQ(r.box("i").h, 80);
}

TEST(Inline, PercentHeightsLookPastInlineAndAnonymousBoxes) {
    // An <img> at height: 100% in a <picture> (airbnb.com's cards): the picture is inline,
    // so it's of the div; likewise in a block-in-inline and through nested inlines.
    const auto r = layout("<div style='width:100px;height:80px'><span><span><i id=a style='display:inline-block;height:100%;width:10px'></i></span></span></div>"
                          "<div style='width:100px;height:60px'><span><i id=b style='display:block;height:50%'></i></span></div>"
                          "<div style='width:100px;height:40px'>text<i id=c style='display:block;height:100%'></i></div>");
    EXPECT_FLOAT_EQ(r.box("a").h, 80);
    EXPECT_FLOAT_EQ(r.box("b").h, 30);
    EXPECT_FLOAT_EQ(r.box("c").h, 40);
}

TEST(Paint, WhatFillsARoundedClipTakesItsCorners) {
    // A card's photo in overflow: hidden with border-radius: cut to the box and rounded.
    const auto r = layout("<div style='width:100px;height:80px;border-radius:12px;overflow:hidden'>"
                          "<div style='width:120px;height:100px;background:red'></div></div>"
                          "<div style='width:100px;height:80px;border-radius:12px;overflow:hidden'>"
                          "<div style='width:50px;height:100px;background:blue'></div></div>");
    std::vector<PaintOp> rects;
    for (const PaintOp& op : r.page.ops)
        if (op.kind == PaintKind::Rect && op.color.a == 255 && (op.color.r == 255 || op.color.b == 255) && op.color.g == 0) rects.push_back(op);
    ASSERT_EQ(rects.size(), 2u);
    EXPECT_FLOAT_EQ(rects[0].w, 100);
    EXPECT_FLOAT_EQ(rects[0].h, 80);
    EXPECT_FLOAT_EQ(rects[0].radius, 12);
    EXPECT_FLOAT_EQ(rects[1].radius, 0);   // it doesn't reach the corners on the right
}

TEST(Paint, AnAbsoluteBoxEscapesClipsBetweenItAndItsContainingBlock) {
    // YouTube: ytd-app absolute (in the viewport) inside a body with overflow:hidden and no
    // height. Clipped by its containing block's overflow (and outer ones), not by others.
    const auto r = layout("<div id=e style='overflow:hidden;height:0'><div id=a style='position:absolute;top:0;width:10px;height:10px;background:#f00'></div></div>"
                          "<div style='position:relative;overflow:hidden;width:20px;height:20px'><div style='overflow:visible'>"
                          "<div id=b style='position:absolute;top:0;left:0;width:50px;height:50px;background:#00f'></div></div></div>");
    int depth = 0, red_depth = -1, blue_depth = -1;
    for (const auto& op : r.page.ops) {
        if (op.kind == PaintKind::ClipBegin) ++depth;
        else if (op.kind == PaintKind::ClipEnd) --depth;
        else if (op.kind == PaintKind::Rect && op.color.r == 255 && op.color.b == 0) red_depth = depth;
        else if (op.kind == PaintKind::Rect && op.color.b == 255 && op.color.r == 0) blue_depth = depth;
    }
    EXPECT_EQ(red_depth, 0);    // e is between it and the viewport: no clip
    EXPECT_EQ(blue_depth, 1);   // its containing block clips it
}

TEST(Paint, OpacityReachesPicturesSvgControlsAndInlines) {
    const auto r = layout("<div style='opacity:.5'><svg width=10 height=10></svg><input type=checkbox><span style='opacity:.5;color:red'>a<b>b</b><i style='background:lime'>i</i></span></div>"
                          "<span style='opacity:0'><svg width=10 height=10></svg></span>");
    int svgs = 0, boxes = 0, texts = 0;
    for (const PaintOp& op : r.page.ops) {
        if (op.kind == PaintKind::Svg) { ++svgs; EXPECT_FLOAT_EQ(op.opacity, 0.5f); }
        if (op.kind == PaintKind::Box && op.box->part == BoxPaint::Part::Checkbox) { ++boxes; EXPECT_FLOAT_EQ(op.opacity, 0.5f); }
        if (op.kind == PaintKind::Text && op.color.r == 255) { ++texts; EXPECT_NEAR(op.color.a, 64, 1) << op.text; }
        if (op.kind == PaintKind::Rect && op.color.g == 255 && op.color.r == 0) EXPECT_NEAR(op.color.a, 64, 1);
    }
    EXPECT_EQ(svgs, 1);   // one that can't be seen isn't drawn
    EXPECT_EQ(boxes, 1);
    EXPECT_EQ(texts, 3);
}

TEST(Inline, AFileButtonsWordsAreOnTheLine) {
    const auto r = layout("<div style='font:13.3333px sans-serif'>Photo <input type=file></div>");
    std::map<std::string, float> y;
    for (const PaintOp& op : r.page.ops)
        if (op.kind == PaintKind::Text) y[op.text.substr(0, 5)] = op.y;
    ASSERT_TRUE(y.contains("Photo") && y.contains("Choos") && y.contains("No fi"));
    EXPECT_NEAR(y["Photo"], y["Choos"], 1.0f);
    EXPECT_NEAR(y["Photo"], y["No fi"], 1.0f);
}

TEST(Inline, QuoteMarksRoundAQ) {
    // elm-lang.org's testimonials: a <q> made by script, its quote marks from the
    // user agent's sheet.
    const auto r = layout("<p><q>hi</q></p>");
    std::string all;
    for (const std::string& t : r.texts()) all += t;
    EXPECT_EQ(all, "\xE2\x80\x9Chi\xE2\x80\x9D");
}

TEST(Images, ContentUrlOnAnImgIsItsPicture) {
    // voidlinux.org's logo: an <img> with no src, its picture in content: url(...).
    struct Sizes : ImageSizes {
        std::optional<std::pair<float, float>> imageSize(const std::string& src) override {
            if (src == "fg.png") return std::pair<float, float>{80, 40};
            return std::nullopt;
        }
    } sizes;
    auto doc = parseHtml("<!doctype html><style>.fg{content:url(fg.png)} .later{content:url(later.png)}</style><body style='margin:0'>"
                         "<img class=fg alt='void logo'><img class=later alt='later'><img src=plain.png>");
    const StyledDocument styles(*doc, css::MediaContext{800, 600});
    FixedText text;
    const PageLayout page = layoutPage(*doc, styles, text, &sizes, 800, 600);
    bool drawn = false;
    for (const PaintOp& op : page.ops) {
        if (op.kind == PaintKind::Image && op.text == "fg.png") drawn = op.w == 80 && op.h == 40;
        EXPECT_NE(op.text, "void logo");
    }
    EXPECT_TRUE(drawn);
    EXPECT_EQ(page.images_wanted, (std::vector<std::string>{"later.png", "plain.png"}));
}

TEST(Inline, ALineOfOnlyAnAtomicHasNoStrutInQuirksModes) {
    // ytn.co.kr: XHTML 1.0 transitional (limited quirks), its 1px ad <iframe> in a <div>
    // a pixel tall, not a line. Standards mode keeps the strut.
    const auto heights = [](const std::string& doctype) {
        Result r;
        r.doc = parseHtml(doctype + "<body style='margin:0;font-size:10px;line-height:20px'>"
                          "<div id=a><span><iframe width=1 height=1 frameborder=0></iframe></span></div>"
                          "<div id=b><img width=3 height=4> x</div>");
        r.styles = std::make_unique<StyledDocument>(*r.doc, css::MediaContext{400, 300});
        FixedText text;
        TestImages images;
        r.page = layoutPage(*r.doc, *r.styles, text, &images, 400, 300);
        return std::pair<float, float>{r.box("a").h, r.box("b").h};
    };
    EXPECT_EQ(heights("<!DOCTYPE html PUBLIC \"-//W3C//DTD XHTML 1.0 Transitional//EN\" \"http://www.w3.org/TR/xhtml1/DTD/xhtml1-transitional.dtd\">"),
              (std::pair<float, float>{1, 20}));
    EXPECT_EQ(heights(""), (std::pair<float, float>{1, 20}));
    EXPECT_EQ(heights("<!doctype html>").first, 20);
}

TEST(Images, LazyOnesAreForWhenTheyComeNear) {
    struct None : ImageSizes {
        std::optional<std::pair<float, float>> imageSize(const std::string&) override { return std::nullopt; }
    } none;
    auto doc = parseHtml("<!doctype html><body style='margin:0'><img src=a.png><div style='height:5000px'></div><img loading=LAZY src=b.png width=10 height=20>");
    const StyledDocument styles(*doc, css::MediaContext{800, 600});
    FixedText text;
    const PageLayout page = layoutPage(*doc, styles, text, &none, 800, 600);
    ASSERT_EQ(page.images_wanted, std::vector<std::string>{"a.png"});
    ASSERT_EQ(page.lazy_images.size(), 1u);
    EXPECT_EQ(page.lazy_images[0].src, "b.png");
    EXPECT_GE(page.lazy_images[0].y, 5000);
}

TEST(Inline, PlainInlinesHaveBoxes) {
    // Scripts measure text by a <span>'s; they were only known of ones with a background or border.
    const auto r = layout("<p style='margin:0'><span id=a>abc</span> <em id=b><b id=c>de</b>f</em><i id=d style='position:relative;top:5px;left:2px'>g</i></p>");
    EXPECT_FLOAT_EQ(r.box("a").x, 0);
    EXPECT_GT(r.box("a").w, 0);
    EXPECT_FLOAT_EQ(r.box("c").x, r.box("b").x);
    EXPECT_LT(r.box("c").w, r.box("b").w);
    EXPECT_FLOAT_EQ(r.box("d").x, r.box("b").x + r.box("b").w + 2);
    EXPECT_FLOAT_EQ(r.box("d").y, r.box("a").y + 5);
}

TEST(Text, LettersToSpace) {
    EXPECT_EQ(spacedLetters("ab c").size(), 4u);
    EXPECT_EQ(spacedLetters("한글").size(), 2u);
    EXPECT_EQ(spacedLetters("e\xCC\x81x").size(), 2u);   // a mark goes with its letter
    EXPECT_EQ(spacedLetters("\xD8\xB3\xD9\x84").size(), 0u);   // letters that join
    EXPECT_EQ(spacedLetters("\xFF\xC3").size(), 2u);     // not UTF-8: no reading past it
}

// What a page draws, less the clips that come to nothing: with nothing in them, or closed
// and the same opened again. (Taken from the last page, a part may have those a fresh one
// hasn't, or not have those it has.)
static std::vector<PaintOp> drawn(const PageLayout& page) {
    std::vector<PaintOp> out;
    std::vector<PaintOp> closed;   // clips just ended, the last ended last
    std::vector<std::pair<PaintOp, std::vector<PaintOp>>> open;   // those begun, and `closed` then
    for (const PaintOp& op : page.ops) {
        if (op.kind == PaintKind::ClipBegin) {
            const auto same = [&](const PaintOp& c) { return c.x == op.x && c.y == op.y && c.w == op.w && c.h == op.h && c.radius == op.radius && c.radius_y == op.radius_y; };
            if (!closed.empty() && same(closed.back())) {
                closed.pop_back();
                out.pop_back();
                open.push_back({op, {}});
            } else {
                open.push_back({op, std::exchange(closed, {})});
                out.push_back(op);
            }
        } else if (op.kind == PaintKind::ClipEnd && !open.empty()) {
            if (!out.empty() && out.back().kind == PaintKind::ClipBegin) {
                out.pop_back();
                closed = std::move(open.back().second);
            } else {
                out.push_back(op);
                closed.push_back(open.back().first);
            }
            open.pop_back();
        } else {
            closed.clear();
            out.push_back(op);
        }
    }
    return out;
}

// Paint-only changes (as animations make them: transforms, opacity, colours of backgrounds and
// borders, corners, filters) painted again on the last layout's boxes: every box and op as a
// layout afresh gives. Changes of other kinds between them are laid out, kept.
TEST(Keep, PaintOnlyChangesPaintAsAfresh) {
    uint32_t seed = std::getenv("FUZZ_SEED") ? static_cast<uint32_t>(std::atoi(std::getenv("FUZZ_SEED"))) : 777;
    const int rounds = std::getenv("FUZZ_ROUNDS") ? std::atoi(std::getenv("FUZZ_ROUNDS")) : 60;
    const auto rnd = [&seed](uint32_t n) {
        seed = seed * 1664525 + 1013904223;
        return (seed >> 8) % n;
    };
    static const char* const kStyles[] = {"", "display:flex", "display:flex;flex-direction:column;height:80px", "display:grid;grid-template-columns:1fr 2fr",
        "display:inline-block;width:60px", "float:left;width:40%", "position:absolute;left:5px;right:9px;top:50%", "position:relative;top:3px", "margin:10px 5%",
        "padding:4%", "width:50%", "display:none", "overflow:hidden", "border:2px solid red", "position:fixed;top:4px;width:30px;height:20px",
        "overflow:hidden;border-radius:9px", "display:table", "display:table-cell;height:40px", "display:inline", "position:absolute;width:50%;height:50%;z-index:-1",
        "position:sticky;top:0", "opacity:.5;z-index:0;position:relative", "transform:translateX(5px)", "display:list-item",
        "display:contents", "display:contents;color:red", "display:inline-block;padding:3px"};
    static const char* const kTags[] = {"div", "span", "p", "button", "li", "b", "table", "td", "section", "img", "a"};
    size_t repainted = 0, patched = 0, places = 0, painted = 0;
    for (int round = 0; round < rounds; ++round) {
        auto doc = parseHtml("<!doctype html><style>b::before{content:'q'} [data-m='1']{transform:translate(7px,3px)} [data-m='2']{transform:rotate(15deg) scale(1.2)}"
                             " [data-m='3']{opacity:.5} [data-m='4']{background:#0a0} [data-m='5']{translate:10% 5px} [data-m='6']{filter:blur(1px)}"
                             " [data-m='7']{border-color:blue} [data-m='8']{border-radius:6px} [data-m='9']{rotate:30deg} [data-m='9'] b::before{transform:scale(2)}"
                             " [data-m='10']{background:linear-gradient(red,blue);opacity:.8;transform:translateY(-4px)}"
                             " [data-m='11']{box-shadow:2px 3px 4px #333} [data-m='12']{outline:2px solid red} [data-m='13']{mask:linear-gradient(#000,transparent);background:#00f}</style><body><div id=top></div></body>");
        std::vector<Node*> all;
        for (Node* c : doc->body()->children)
            if (c->isElement()) all.push_back(c);
        const auto setAttribute = [](Node* n, const char* name, const std::string& value) {
            for (Attribute& a : n->attrs)
                if (a.name == name) {
                    a.value = value;
                    return;
                }
            n->attrs.push_back({name, value});
        };
        for (int i = 0; i < 25; ++i) {
            Node* parent = all[rnd(static_cast<uint32_t>(all.size()))];
            Node* n = doc->make(NodeType::Element);
            n->name = kTags[rnd(std::size(kTags))];
            n->ns = Namespace::Html;
            if (n->name == "a") n->attrs.push_back(Attribute{"href", "#x"});
            if (rnd(2)) n->attrs.push_back(Attribute{"style", kStyles[rnd(std::size(kStyles))]});
            parent->insertBefore(n, nullptr);
            all.push_back(n);
            if (rnd(3)) {
                Node* t = doc->make(NodeType::Text);
                t->data = rnd(2) ? "some words to wrap " : "word";
                n->insertBefore(t, nullptr);
            }
        }
        LayoutState state;
        std::unique_ptr<StyledDocument> styles;
        FixedText text;
        std::optional<PageLayout> last;
        for (int step = 0; step < 25; ++step) {
            Node* n = all[rnd(static_cast<uint32_t>(all.size()))];
            const bool paint_only = styles && rnd(4) != 0;
            if (paint_only) setAttribute(n, "data-m", std::to_string(rnd(14)));
            else setAttribute(n, "style", kStyles[rnd(std::size(kStyles))]);
            auto next = std::make_unique<StyledDocument>(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
            std::optional<PageLayout> a;
            // (Any change, as long as nothing gains or loses a box: what repaintPage takes
            // must be what laying out gives; what it can't, it refuses.)
            // (Given the last page, half the time: a change to boxes' decoration alone is
            // painted into it.)
            PageLayout previous;
            const bool give = last && rnd(2);
            if (give) previous = *last;
            if (paint_only || (styles && showsAsBefore({n}, *styles, *next)))
                a = repaintPage(*doc, *next, text, nullptr, 400, 300, nullptr, state, give ? &previous : nullptr);
            if (a) ++repainted;
            else a = layoutPage(*doc, *next, text, nullptr, 400, 300, nullptr, &state, /*places_only=*/rnd(2) != 0);
            // (Only where things are, as for a script's question: as the whole would have
            // them, and the rest then painted from there.)
            if (a->places_only) {
                ++places;
                auto whole = repaintPage(*doc, *next, text, nullptr, 400, 300, nullptr, state);
                if (whole) ++painted;
                else whole = layoutPage(*doc, *next, text, nullptr, 400, 300, nullptr, &state);   // (a box's style not known)
                ASSERT_FALSE(whole->places_only);
                ASSERT_EQ(a->height, whole->height) << round << " " << step;
                ASSERT_EQ(a->pins.size(), whole->pins.size()) << round << " " << step;
                ASSERT_EQ(a->links.size(), whole->links.size()) << round << " " << step;
                for (size_t i = 0; i < a->links.size(); ++i) {
                    ASSERT_EQ(a->links[i].x, whole->links[i].x) << round << " " << step;
                    ASSERT_EQ(a->links[i].y, whole->links[i].y) << round << " " << step;
                }
                a->ops = std::move(whole->ops);
                a->state_painted = whole->state_painted;
                a->places_only = false;
            }
            if (give && a && previous.ops.empty() && !a->ops.empty()) ++patched;
            last = *a;
            styles = std::move(next);
            const PageLayout b = layoutPage(*doc, *styles, text, nullptr, 400, 300);
            ASSERT_EQ(a->boxes.size(), b.boxes.size()) << round << " " << step;
            const std::vector<PaintOp> ours = drawn(*a), theirs = drawn(b);
            ASSERT_EQ(ours.size(), theirs.size()) << round << " " << step;
            for (size_t i = 0; i < b.boxes.size(); ++i) {
                ASSERT_EQ(a->boxes[i].node, b.boxes[i].node) << round << " " << step;
                ASSERT_NEAR(a->boxes[i].x, b.boxes[i].x, 0.01) << round << " " << step;
                ASSERT_NEAR(a->boxes[i].y, b.boxes[i].y, 0.01) << round << " " << step;
                ASSERT_NEAR(a->boxes[i].w, b.boxes[i].w, 0.01) << round << " " << step;
                ASSERT_NEAR(a->boxes[i].h, b.boxes[i].h, 0.01) << round << " " << step;
            }
            for (size_t i = 0; i < theirs.size(); ++i) {
                const PaintOp &p = ours[i], &q = theirs[i];
                ASSERT_EQ(static_cast<int>(p.kind), static_cast<int>(q.kind)) << round << " " << step << " op " << i;
                ASSERT_NEAR(p.x, q.x, 0.01) << round << " " << step << " op " << i;
                ASSERT_NEAR(p.y, q.y, 0.01) << round << " " << step << " op " << i;
                ASSERT_NEAR(p.w, q.w, 0.01) << round << " " << step << " op " << i;
                ASSERT_NEAR(p.h, q.h, 0.01) << round << " " << step << " op " << i;
                ASSERT_TRUE(p.color == q.color) << round << " " << step << " op " << i;
                ASSERT_EQ(p.text, q.text) << round << " " << step << " op " << i;
                ASSERT_EQ(!p.box, !q.box) << round << " " << step << " op " << i;
                ASSERT_EQ(!p.gradient, !q.gradient) << round << " " << step << " op " << i;
                if (p.box && q.box) {
                    ASSERT_EQ(static_cast<int>(p.box->part), static_cast<int>(q.box->part)) << round << " " << step << " op " << i;
                    ASSERT_TRUE(p.box->background == q.box->background) << round << " " << step << " op " << i;
                    ASSERT_EQ(p.box->masks.size(), q.box->masks.size()) << round << " " << step << " op " << i;
                    ASSERT_NEAR(p.box->shadow.blur, q.box->shadow.blur, 1e-4) << round << " " << step << " op " << i;
                    for (int c = 0; c < 4; ++c) ASSERT_TRUE(p.box->colors[c] == q.box->colors[c]) << round << " " << step << " op " << i;
                }
                ASSERT_NEAR(p.opacity, q.opacity, 1e-4) << round << " " << step << " op " << i;
                ASSERT_NEAR(p.blur, q.blur, 1e-4) << round << " " << step << " op " << i;
                for (float Matrix::* f : {&Matrix::a, &Matrix::b, &Matrix::c, &Matrix::d, &Matrix::e, &Matrix::f})
                    ASSERT_NEAR(p.transform.*f, q.transform.*f, 1e-3) << round << " " << step << " op " << i;
            }
            ASSERT_NEAR(a->height, b.height, 0.01) << round << " " << step;
        }
    }
    EXPECT_GT(repainted, static_cast<size_t>(rounds * 5));   // (most paint-only changes were painted again)
    EXPECT_GT(places, static_cast<size_t>(rounds * 2));
    EXPECT_GT(painted, places * 3 / 4);   // (most from the boxes kept)
    EXPECT_GT(patched, static_cast<size_t>(rounds / 2));      // (and some only their decoration)
}

// A pulsing dot (MediaWiki's: an empty ::before, scaled and faded for ever) and a spinner
// (an empty div, turned): each step painted again alone, into the last page, as laying it
// all out would paint it; and where they are (getBoundingClientRect's) with them.
TEST(Keep, MovedEmptyBoxesPaintedAlone) {
    std::string steps;
    for (int k = 0; k <= 12; ++k)
        steps += ".dot[data-k='" + std::to_string(k) + "']::before{transform:scale(" + std::to_string(0.1 + k * 0.07) + ");opacity:" + std::to_string(0.3 + k * 0.05) + "}";
    auto doc = parseHtml("<!doctype html><style>p{margin:8px} .dot{position:relative;left:40px}"
                         " .dot::before{content:'';display:block;position:absolute;width:36px;height:36px;top:-18px;left:-18px;border-radius:50%;background:#36c}"
                         " #spin{width:20px;height:20px;border:3px solid #ccc;border-top-color:#36c;border-radius:50%}" + steps + "</style>"
                         "<body><p>Some text before</p><span class=dot id=dot data-k=0></span><div id=box style='transform:translate(5px,5px)'><div id=spin></div></div><p>and after</p></body>");
    const auto byId = [&](const char* id) {
        std::vector<Node*> todo{doc->root()};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) return n;
            for (Node* k : n->children) todo.push_back(k);
        }
        return static_cast<Node*>(nullptr);
    };
    Node* dot = byId("dot");
    Node* spin = byId("spin");
    ASSERT_TRUE(dot && spin);
    const auto set = [](Node* n, const char* name, const std::string& v) {
        for (Attribute& a : n->attrs)
            if (a.name == name) {
                a.value = v;
                return;
            }
        n->attrs.push_back({name, v});
    };
    LayoutState state;
    FixedText text;
    set(spin, "style", "transform:rotate(10deg)");
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, nullptr);
    std::optional<PageLayout> last = layoutPage(*doc, *styles, text, nullptr, 400, 300, nullptr, &state);
    int patched = 0;
    for (int step = 1; step <= 12; ++step) {
        set(dot, "data-k", std::to_string(step));
        set(spin, "style", "transform:rotate(" + std::to_string(10 + step * 30) + "deg)" + (step % 4 == 0 ? ";border-top-color:red" : ""));
        auto next = std::make_unique<StyledDocument>(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
        PageLayout previous = *last;
        // (Every other step told which elements changed, as an animation's frame does: only
        // those looked at.)
        const std::vector<StyleChange> changed{{dot, 1}, {spin, 0}};
        std::optional<PageLayout> a = repaintPage(*doc, *next, text, nullptr, 400, 300, nullptr, state, &previous, false, step % 2 ? &changed : nullptr);
        ASSERT_TRUE(a) << step;
        if (previous.ops.empty()) ++patched;   // (the last page, given back)
        styles = std::move(next);
        const PageLayout b = layoutPage(*doc, *styles, text, nullptr, 400, 300);
        ASSERT_EQ(a->ops.size(), b.ops.size()) << step;
        for (size_t i = 0; i < b.ops.size(); ++i) {
            const PaintOp &p = a->ops[i], &q = b.ops[i];
            ASSERT_EQ(static_cast<int>(p.kind), static_cast<int>(q.kind)) << step << " op " << i;
            ASSERT_NEAR(p.x, q.x, 0.01) << step << " op " << i;
            ASSERT_NEAR(p.y, q.y, 0.01) << step << " op " << i;
            ASSERT_TRUE(p.color == q.color) << step << " op " << i;
            ASSERT_NEAR(p.opacity, q.opacity, 1e-4) << step << " op " << i;
            ASSERT_EQ(!p.box, !q.box) << step << " op " << i;
            if (p.box && q.box) for (int c = 0; c < 4; ++c) ASSERT_TRUE(p.box->colors[c] == q.box->colors[c]) << step << " op " << i;
            for (float Matrix::* f : {&Matrix::a, &Matrix::b, &Matrix::c, &Matrix::d, &Matrix::e, &Matrix::f})
                ASSERT_NEAR(p.transform.*f, q.transform.*f, 1e-3) << step << " op " << i;
        }
        ASSERT_EQ(a->boxes.size(), b.boxes.size()) << step;
        for (size_t i = 0; i < b.boxes.size(); ++i) {
            ASSERT_EQ(a->boxes[i].node, b.boxes[i].node) << step;
            ASSERT_NEAR(a->boxes[i].x, b.boxes[i].x, 0.01) << step << " box " << i;
            ASSERT_NEAR(a->boxes[i].w, b.boxes[i].w, 0.01) << step << " box " << i;
        }
        last = std::move(a);
    }
    EXPECT_EQ(patched, 12);   // (every step: none laid out or painted whole)
}

// A line of a rolling list, text and all, slid up and faded in (daum.net's trend list,
// each of its frames painting the whole page): painted again alone, with what's in it, as
// laying it all out would paint it. One holding a positioned box (painted apart from it)
// is painted whole, rightly too.
TEST(Keep, MovedBoxesWithContentsPaintedAlone) {
    std::string steps;
    for (int k = 0; k <= 10; ++k)
        steps += ".link[data-k='" + std::to_string(k) + "']{transform:translateY(" + std::to_string(30 - k * 3) + "px);opacity:" + std::to_string(0.05 + k / 11.0) + "}";
    auto doc = parseHtml("<!doctype html><style>ol{margin:0;padding:0;list-style:none} .link{display:flex;align-items:center;height:32px}"
                         " .num{width:20px} #holder{transform:translate(2px,2px);position:relative} #pinned{position:absolute;left:4px;top:4px;width:10px;height:10px;background:red}"
                         + steps + "</style><body><p>Above</p><ol><li><a class=link id=l1 data-k=0 href=#><span class=num>1</span><span class=tit>Trend one</span></a></li>"
                         "<li><a class=link href=#><span class=num>2</span><span class=tit>Trend two</span></a></li></ol>"
                         "<div id=holder>held <i>text</i><span id=pinned></span></div><p>Below</p></body>");
    const auto byId = [&](const char* id) {
        std::vector<Node*> todo{doc->root()};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) return n;
            for (Node* k : n->children) todo.push_back(k);
        }
        return static_cast<Node*>(nullptr);
    };
    Node* link = byId("l1");
    Node* holder = byId("holder");
    ASSERT_TRUE(link && holder);
    const auto set = [](Node* n, const char* name, const std::string& v) {
        for (Attribute& a : n->attrs)
            if (a.name == name) {
                a.value = v;
                return;
            }
        n->attrs.push_back({name, v});
    };
    LayoutState state;
    FixedText text;
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, nullptr);
    std::optional<PageLayout> last = layoutPage(*doc, *styles, text, nullptr, 400, 300, nullptr, &state);
    int patched = 0, link_only = 0;
    for (int step = 1; step <= 10; ++step) {
        set(link, "data-k", std::to_string(step));
        const bool also_holder = step % 3 == 0;   // (its positioned box: the page painted whole)
        if (also_holder) set(holder, "style", "transform:translate(" + std::to_string(2 + step) + "px,2px)");
        else ++link_only;
        auto next = std::make_unique<StyledDocument>(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
        PageLayout previous = *last;
        std::optional<PageLayout> a = repaintPage(*doc, *next, text, nullptr, 400, 300, nullptr, state, &previous, false, nullptr);
        ASSERT_TRUE(a) << step;
        if (previous.ops.empty()) ++patched;   // (the last page, given back)
        styles = std::move(next);
        const PageLayout b = layoutPage(*doc, *styles, text, nullptr, 400, 300);
        ASSERT_EQ(a->ops.size(), b.ops.size()) << step;
        for (size_t i = 0; i < b.ops.size(); ++i) {
            const PaintOp &p = a->ops[i], &q = b.ops[i];
            ASSERT_EQ(static_cast<int>(p.kind), static_cast<int>(q.kind)) << step << " op " << i;
            ASSERT_EQ(p.text, q.text) << step << " op " << i;
            ASSERT_NEAR(p.x, q.x, 0.01) << step << " op " << i;
            ASSERT_NEAR(p.y, q.y, 0.01) << step << " op " << i;
            ASSERT_NEAR(p.w, q.w, 0.01) << step << " op " << i;
            ASSERT_TRUE(p.color == q.color) << step << " op " << i;
            ASSERT_NEAR(p.opacity, q.opacity, 1e-4) << step << " op " << i;
            for (float Matrix::* f : {&Matrix::a, &Matrix::b, &Matrix::c, &Matrix::d, &Matrix::e, &Matrix::f})
                ASSERT_NEAR(p.transform.*f, q.transform.*f, 1e-3) << step << " op " << i;
        }
        ASSERT_EQ(a->boxes.size(), b.boxes.size()) << step;
        for (size_t i = 0; i < b.boxes.size(); ++i) {
            ASSERT_EQ(a->boxes[i].node, b.boxes[i].node) << step;
            ASSERT_NEAR(a->boxes[i].x, b.boxes[i].x, 0.01) << step << " box " << i;
            ASSERT_NEAR(a->boxes[i].y, b.boxes[i].y, 0.01) << step << " box " << i;
            ASSERT_NEAR(a->boxes[i].w, b.boxes[i].w, 0.01) << step << " box " << i;
        }
        last = std::move(a);
    }
    EXPECT_GE(patched, link_only - 1);   // (each step only the line moved: it alone painted)
    EXPECT_GT(patched, 0);
}

// A strip sliding along inside boxes that clip it, with something positioned in it (painted
// after the rest, the clips around it opened again: naver.com's rolling prices): painted
// again alone all the same, and which of the page's ops those are is said.
TEST(Keep, MovedBoxesInClipsPaintedAlone) {
    auto doc = parseHtml("<!doctype html><style>p{margin:8px} #outer{overflow:hidden;width:300px} #inner{overflow:hidden;width:200px;height:60px;border-radius:9px;position:relative}"
                         " #strip{display:flex;width:400px;will-change:transform} .cell{width:200px;height:60px;overflow:hidden;background:#eee}"
                         " .up{position:relative;z-index:1;height:20px;overflow:hidden} #strip i{position:absolute;left:3px;top:30px}</style>"
                         "<body><p>Above</p><div id=outer><div id=inner><div id=strip><div class=cell><div class=up>one</div>1,234<i>a</i></div>"
                         "<div class=cell><div class=up>two</div>5,678</div></div></div></div><p>Below</p></body>");
    Node* strip = nullptr;
    std::vector<Node*> todo{doc->root()};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (const std::string* v = n->attr("id"); v && *v == "strip") strip = n;
        for (Node* k : n->children) todo.push_back(k);
    }
    ASSERT_TRUE(strip);
    strip->attrs.push_back({"style", "transform:translateX(0px)"});
    LayoutState state;
    FixedText text;
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, nullptr);
    std::optional<PageLayout> last = layoutPage(*doc, *styles, text, nullptr, 400, 300, nullptr, &state);
    for (int step = 1; step <= 10; ++step) {
        strip->attrs.back().value = "transform:translateX(-" + std::to_string(step * 17) + "px)";
        auto next = std::make_unique<StyledDocument>(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
        const PageLayout before = *last;
        PageLayout previous = std::move(*last);
        const std::vector<StyleChange> changed{{strip, 0}};
        std::optional<PageLayout> a = repaintPage(*doc, *next, text, nullptr, 400, 300, nullptr, state, &previous, false, step % 2 ? &changed : nullptr);
        ASSERT_TRUE(a) << step;
        EXPECT_TRUE(a->patched) << step;
        ASSERT_EQ(a->patched_ops.size(), 1u) << step;
        const auto [from, count] = a->patched_ops[0];
        EXPECT_LT(count, a->ops.size()) << step;
        styles = std::move(next);
        const PageLayout b = layoutPage(*doc, *styles, text, nullptr, 400, 300);
        EXPECT_FALSE(b.patched);
        ASSERT_EQ(a->ops.size(), b.ops.size()) << step;
        ASSERT_EQ(a->ops.size(), before.ops.size()) << step;
        for (size_t i = 0; i < b.ops.size(); ++i) {
            const auto same = [&](const PaintOp& p, const PaintOp& q) {
                return p.kind == q.kind && p.text == q.text && std::abs(p.x - q.x) < 0.01f && std::abs(p.y - q.y) < 0.01f && std::abs(p.w - q.w) < 0.01f &&
                       std::abs(p.h - q.h) < 0.01f && p.radius == q.radius && p.color == q.color && p.node == q.node;
            };
            EXPECT_TRUE(same(a->ops[i], b.ops[i])) << step << " op " << i;
            if (i < from || i >= from + count) EXPECT_TRUE(same(a->ops[i], before.ops[i])) << step << " op " << i << " changed, and not said to be";
        }
        ASSERT_EQ(a->boxes.size(), b.boxes.size()) << step;
        for (size_t i = 0; i < b.boxes.size(); ++i) EXPECT_NEAR(a->boxes[i].x, b.boxes[i].x, 0.01) << step << " box " << i;
        last = std::move(a);
    }
}

// What's hidden (visibility: hidden) draws nothing, and slides all the same (11st.co.kr's
// countdowns, the digits of those not shown rolling too): nothing painted again for it, but
// where it is now is known. One that shows, sliding with it, is painted.
TEST(Keep, HiddenBoxesMovedPaintNothing) {
    auto doc = parseHtml("<!doctype html><style>.roll{display:block;width:20px;will-change:transform} .roll b{display:block;height:40px}</style>"
                         "<body><p>12 34</p><div style='visibility:hidden'><span class=roll><b>1</b><b>2</b></span></div>"
                         "<div style='visibility:hidden'><span class=roll><b>1</b><b>2</b></span></div>"
                         "<div><span class=roll><b>1</b><b>2</b></span></div></body>");
    std::vector<Node*> rolls;
    std::vector<Node*> todo{doc->root()};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (const std::string* v = n->attr("class"); v && *v == "roll") rolls.push_back(n);
        for (size_t i = n->children.size(); i-- > 0;) todo.push_back(n->children[i]);
    }
    ASSERT_EQ(rolls.size(), 3u);
    for (Node* r : rolls) r->attrs.push_back({"style", "transform:translateY(0px)"});
    LayoutState state;
    FixedText text;
    auto styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, nullptr);
    PageLayout page = layoutPage(*doc, *styles, text, nullptr, 400, 300, nullptr, &state);
    for (int step = 1; step <= 6; ++step) {
        const size_t moving = step <= 3 ? 2 : 3;   // (the hidden ones; then the one shown too)
        std::vector<StyleChange> changed;
        for (size_t i = 0; i < moving; ++i) {
            rolls[i]->attrs.back().value = "transform:translateY(-" + std::to_string(step * 6) + "px)";
            changed.push_back({rolls[i], 0});
        }
        auto next = std::make_unique<StyledDocument>(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
        std::optional<PageLayout> a = repaintPage(*doc, *next, text, nullptr, 400, 300, nullptr, state, &page, false, step % 2 ? &changed : nullptr);
        ASSERT_TRUE(a) << step;
        EXPECT_TRUE(a->patched) << step;
        EXPECT_EQ(a->patched_ops.size(), moving - 2) << step;
        styles = std::move(next);
        const PageLayout b = layoutPage(*doc, *styles, text, nullptr, 400, 300);
        ASSERT_EQ(a->ops.size(), b.ops.size()) << step;
        for (size_t i = 0; i < b.ops.size(); ++i) {
            EXPECT_EQ(a->ops[i].text, b.ops[i].text) << step << " op " << i;
            EXPECT_NEAR(a->ops[i].y, b.ops[i].y, 0.01) << step << " op " << i;
        }
        ASSERT_EQ(a->boxes.size(), b.boxes.size()) << step;
        for (size_t i = 0; i < b.boxes.size(); ++i) {
            EXPECT_EQ(a->boxes[i].node, b.boxes[i].node) << step << " box " << i;
            EXPECT_NEAR(a->boxes[i].y, b.boxes[i].y, 0.01) << step << " box " << i;
        }
        page = std::move(*a);
    }
}

// Boxes kept whole aren't gone through again when the page is laid out: what's known of
// those in them (where each is held, what it's in, its turn in painting) still stands, when
// boxes come before them and go, and one of them alone is painted again.
TEST(Keep, WhatsInKeptBoxesIsStillKnown) {
    auto doc = parseHtml("<!doctype html><style>p{margin:4px} .r{position:relative;height:20px} .m{will-change:transform;width:50px}"
                         " .a{position:absolute;left:5px;top:2px} .b{position:absolute;left:9px;top:4px}</style>"
                         "<body><p id=first>One</p><p id=gone>Two <b>words</b></p>"
                         "<div><div class=r><i class=a>under</i><i class=b>over</i></div><div class=m id=m><i class=a>in</i>moves</div></div>"
                         "<div class=r><i class=b>last</i></div></body>");
    Node *first = nullptr, *gone = nullptr, *m = nullptr;
    std::vector<Node*> todo{doc->root()};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (const std::string* v = n->attr("id")) (*v == "first" ? first : *v == "gone" ? gone : m) = n;
        for (Node* k : n->children) todo.push_back(k);
    }
    ASSERT_TRUE(first && gone && m);
    m->attrs.push_back({"style", "transform:translateX(0px)"});
    LayoutState state;
    FixedText text;
    const auto styled = [&](const StyledDocument* was) {
        return std::make_unique<StyledDocument>(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, was);
    };
    const auto same = [&](const PageLayout& a, const PageLayout& b, int step) {
        ASSERT_EQ(a.ops.size(), b.ops.size()) << step;
        for (size_t i = 0; i < b.ops.size(); ++i) {
            EXPECT_TRUE(a.ops[i].kind == b.ops[i].kind && a.ops[i].text == b.ops[i].text) << step << " op " << i << " " << a.ops[i].text << " for " << b.ops[i].text;
            EXPECT_NEAR(a.ops[i].x, b.ops[i].x, 0.01) << step << " op " << i;
            EXPECT_NEAR(a.ops[i].y, b.ops[i].y, 0.01) << step << " op " << i;
        }
        ASSERT_EQ(a.boxes.size(), b.boxes.size()) << step;
        for (size_t i = 0; i < b.boxes.size(); ++i) {
            EXPECT_EQ(a.boxes[i].node, b.boxes[i].node) << step << " box " << i;
            EXPECT_NEAR(a.boxes[i].y, b.boxes[i].y, 0.01) << step << " box " << i;
        }
    };
    auto styles = styled(nullptr);
    PageLayout page = layoutPage(*doc, *styles, text, nullptr, 400, 300, nullptr, &state);
    std::vector<Node*>& in = doc->body()->children;
    const auto at = static_cast<size_t>(std::find(in.begin(), in.end(), gone) - in.begin());
    ASSERT_LT(at, in.size());
    for (int step = 1; step <= 12; ++step) {
        // The boxes before them fewer, then as many again; or a word of the first line's.
        if (step % 3 == 1) in.erase(in.begin() + static_cast<std::ptrdiff_t>(at));
        else if (step % 3 == 2) in.insert(in.begin() + static_cast<std::ptrdiff_t>(at), gone);
        else first->children[0]->data += " more";
        styles = styled(styles.get());
        page = layoutPage(*doc, *styles, text, nullptr, 400, 300, nullptr, &state, step % 4 == 0, &page);
        if (step % 4 == 0) page = layoutPage(*doc, *styles, text, nullptr, 400, 300, nullptr, &state, false, &page);
        EXPECT_GT(state.kept, 0u) << step;
        same(page, layoutPage(*doc, *styles, text, nullptr, 400, 300), step);
        // One deep in a kept box found, and it alone painted again.
        m->attrs.back().value = "transform:translateX(" + std::to_string(step * 3) + "px)";
        auto next = styled(styles.get());
        const std::vector<StyleChange> changed{{m, 0}};
        std::optional<PageLayout> again = repaintPage(*doc, *next, text, nullptr, 400, 300, nullptr, state, &page, false, &changed);
        ASSERT_TRUE(again) << step;
        EXPECT_TRUE(again->patched) << step;
        styles = std::move(next);
        same(*again, layoutPage(*doc, *styles, text, nullptr, 400, 300), step);
        page = std::move(*again);
    }
}

// Nothing laid out yet, or a style change a box can't take: nothing painted again.
// A change painted alone goes in the place of the box's own decoration, not of another's just
// like it; and one that takes in all that's in the box, a mask, isn't its decoration's.
TEST(Keep, PaintedAloneInItsOwnPlace) {
    const auto check = [](const char* body, const char* before, const char* after) {
        auto doc = parseHtml(std::string("<!doctype html><body>") + body + "</body>");
        Node* x = nullptr;
        std::vector<Node*> todo{doc->root()};
        while (!todo.empty()) {
            Node* n = todo.back();
            todo.pop_back();
            if (n->attr("id")) x = n;
            for (Node* k : n->children) todo.push_back(k);
        }
        ASSERT_TRUE(x) << body;
        x->attrs.push_back({"style", before});
        LayoutState state;
        FixedText text;
        const StyledDocument s0(*doc, css::MediaContext{400, 300});
        PageLayout page = layoutPage(*doc, s0, text, nullptr, 400, 300, nullptr, &state);
        x->attrs.back().value = after;
        const StyledDocument s1(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, &s0);
        const std::optional<PageLayout> again = repaintPage(*doc, s1, text, nullptr, 400, 300, nullptr, state, &page);
        ASSERT_TRUE(again) << body;
        const std::vector<PaintOp> ours = drawn(*again), theirs = drawn(layoutPage(*doc, s1, text, nullptr, 400, 300));
        ASSERT_EQ(ours.size(), theirs.size()) << body << " " << after;
        for (size_t i = 0; i < theirs.size(); ++i) {
            EXPECT_EQ(static_cast<int>(ours[i].kind), static_cast<int>(theirs[i].kind)) << body << " " << after << " op " << i;
            EXPECT_NEAR(ours[i].x, theirs[i].x, 0.01) << body << " " << after << " op " << i;
            EXPECT_NEAR(ours[i].w, theirs[i].w, 0.01) << body << " " << after << " op " << i;
        }
    };
    const char* const moved = "transform:translateX(5px)";
    check("<button></button><div id=x></div>", moved, "transform:translateX(5px);box-shadow:2px 3px 4px #333");
    check("<div id=x></div><a href=x>word</a><li></li>", moved, "transform:translateX(5px);outline:2px solid red");
    check("<button></button><div id=x></div>", "transform:translateX(5px);box-shadow:2px 3px 4px #333", moved);
    const char* const mask = "background:#00f;mask:linear-gradient(#000,transparent)";
    check("<div id=x><p>in it</p></div>", "background:#0a0", mask);
    check("<div id=x><p>in it</p></div>", mask, "background:#0a0");
}

TEST(Table, WhatsPositionedRightInItIsLaidOut) {
    const auto r = layout("<style>.p{position:absolute;top:4px;width:30px;height:20px}</style>"
                          "<div style='display:table'><div id=a class=p style='position:fixed'><p id=in style='margin:0'>w</p></div>"
                          "<div style='display:table-row-group'><div id=b class=p></div><div style='display:table-row'><div id=c class=p></div>"
                          "<div style='display:table-cell'>cell</div></div></div></div>");
    for (const char* id : {"a", "b", "c"}) {
        EXPECT_FLOAT_EQ(r.box(id).w, 30) << id;
        EXPECT_FLOAT_EQ(r.box(id).h, 20) << id;
        EXPECT_FLOAT_EQ(r.box(id).y, 4) << id;
    }
    EXPECT_FLOAT_EQ(r.box("in").w, 30);
}

// What's drawn of what's unchanged comes from the last page, not painted again: what's in
// flow, and what's positioned in it, joined to the clips of what's before and after.
TEST(Keep, UnchangedPartsAreTakenFromTheLastPage) {
    std::string html = "<!doctype html><style>p{margin:4px} .c{position:relative;overflow:hidden;height:60px} .a{position:absolute;left:5px;top:2px}"
                       " .z{position:absolute;left:9px;top:4px;z-index:3} .u{position:absolute;z-index:-1;top:0}</style><body><p id=first>One</p>";
    for (int i = 0; i < 6; ++i) {
        const std::string n = std::to_string(i);
        html += "<section class=" + std::string(i % 2 ? "c" : "n") + "><p>a" + n + "</p><p>b" + n + "</p><p>c" + n + " <b>bold</b></p><p>d" + n + "</p><i class=a>under" + n +
                "</i><i class=z>over" + n + "</i><p>e" + n + "</p><p>f" + n + "</p><p>g</p><p>h</p><p>i</p><p>j</p>" + (i == 4 ? "<i class=u>below</i>" : "") + "</section>";
    }
    auto doc = parseHtml(html + "<p>last</p></body>");
    Node* first = nullptr;
    for (Node* c : doc->body()->children)
        if (c->isHtml("p")) { first = c; break; }
    ASSERT_TRUE(first);
    LayoutState state;
    FixedText text;
    std::unique_ptr<StyledDocument> styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{400, 300});
    PageLayout page = layoutPage(*doc, *styles, text, nullptr, 400, 300, nullptr, &state);
    // (Marked, to know what's the same one.)
    const auto marked = [](const PageLayout& p) {
        return static_cast<size_t>(std::count_if(p.ops.begin(), p.ops.end(), [](const PaintOp& o) { return o.kind == PaintKind::Text && o.opacity == 0.25f; }));
    };
    for (PaintOp& o : page.ops)
        if (o.kind == PaintKind::Text) o.opacity = 0.25f;
    const size_t all = marked(page);
    for (int step = 0; step < 40; ++step) {
        first->children[0]->data = step % 2 ? "One" : "Two";
        styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
        if (step % 3 == 0) page = layoutPage(*doc, *styles, text, nullptr, 400, 300, nullptr, &state, /*places_only=*/true, &page);
        page = layoutPage(*doc, *styles, text, nullptr, 400, 300, nullptr, &state, false, &page);
        // (All but the first line, the last, and the section with something under it.)
        // (Till they're of too long ago to be known: afresh once, then taken again.)
        if (step < 20) EXPECT_GE(marked(page) + 18, all) << step;
        const PageLayout afresh = layoutPage(*doc, *styles, text, nullptr, 400, 300);
        const std::vector<PaintOp> ours = drawn(page), theirs = drawn(afresh);
        ASSERT_EQ(ours.size(), theirs.size()) << step;
        for (size_t i = 0; i < theirs.size(); ++i) {
            EXPECT_TRUE(ours[i].kind == theirs[i].kind && ours[i].text == theirs[i].text) << step << " op " << i;
            EXPECT_NEAR(ours[i].y, theirs[i].y, 0.01) << step << " op " << i;
        }
        EXPECT_FLOAT_EQ(page.height, afresh.height);
    }
    // One of them moved: it and what's after it, painted where they are now.
    first->children[0]->data = "One and a good many more words, enough of them for this to be three lines or so of text at this width";
    styles = std::make_unique<StyledDocument>(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
    page = layoutPage(*doc, *styles, text, nullptr, 400, 300, nullptr, &state, false, &page);
    EXPECT_EQ(marked(page), 0u);
}

TEST(Keep, RepaintOnlyWhatItCan) {
    auto doc = parseHtml("<!doctype html><body><div id=a style='transform:translateX(5px)'>x</div></body>");
    FixedText text;
    LayoutState state;
    StyledDocument s1(*doc, css::MediaContext{400, 300});
    EXPECT_FALSE(repaintPage(*doc, s1, text, nullptr, 400, 300, nullptr, state).has_value());
    (void)layoutPage(*doc, s1, text, nullptr, 400, 300, nullptr, &state);
    Node* a = doc->body()->children[0];
    ASSERT_TRUE(a->isElement() && a->attrs.size() == 2);
    a->attrs[1].value = "transform:translateX(50px)";
    StyledDocument s2(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, &s1);
    auto again = repaintPage(*doc, s2, text, nullptr, 400, 300, nullptr, state);
    ASSERT_TRUE(again.has_value());
    float x = -1;
    for (const ElementBox& e : again->boxes)
        if (e.node == a) x = e.x;
    EXPECT_NEAR(x, 58, 0.01);   // body's 8px margin, moved 50
    // Laid out by something else now (display): not painted again.
    a->attrs[1].value = "display:inline;transform:translateX(50px)";
    StyledDocument s3(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, &s2);
    EXPECT_FALSE(repaintPage(*doc, s3, text, nullptr, 400, 300, nullptr, state).has_value());
    // Another viewport: neither.
    StyledDocument s4(*doc, css::MediaContext{500, 300});
    EXPECT_FALSE(repaintPage(*doc, s4, text, nullptr, 500, 300, nullptr, state).has_value());
}

// A link's attributes may move in memory when a script sets another: its kept text's link is
// its element's still, with the address it has now (it was the old text's place: a crash).
// An <img> given a width and a height in px is that size whatever its picture: its picture
// coming lays out nothing again, and is painted all the same (daum.net's thumbnails, coming
// one by one, had the whole page laid out each). One without a size is laid out by it.
TEST(Keep, FixedSizeImgsPictureComingLaysOutNothing) {
    struct Sizes : ImageSizes {
        bool come = false;
        std::optional<std::pair<float, float>> imageSize(const std::string& src) override {
            if (come && (src == "a.png" || src == "b.png")) return std::pair<float, float>{80, 60};
            return std::nullopt;
        }
        bool imageLoading(const std::string&) override { return !come; }
    };
    const auto run = [](const char* img) {
        auto doc = parseHtml(std::string("<!doctype html><body style='margin:0'><div><p>text before</p>") + img + "<p id=after>after</p></div>");
        const StyledDocument styles(*doc, css::MediaContext{400, 300});
        FixedText text;
        Sizes sizes;
        LayoutState state;
        (void)layoutPage(*doc, styles, text, &sizes, 400, 300, nullptr, &state);
        (void)layoutPage(*doc, styles, text, &sizes, 400, 300, nullptr, &state);
        const size_t unchanged = state.made;   // (what a layout with nothing changed makes)
        sizes.come = true;
        const PageLayout second = layoutPage(*doc, styles, text, &sizes, 400, 300, nullptr, &state);
        const size_t made = state.made - unchanged;
        const PageLayout fresh = layoutPage(*doc, styles, text, &sizes, 400, 300);
        bool painted = false;
        for (const PaintOp& op : second.ops)
            if (op.kind == PaintKind::Image && op.text == "a.png") painted = op.w > 0 && op.h > 0;
        float after = -1, after_fresh = -1;
        for (const auto& b : second.boxes)
            if (const std::string* id = b.node->attr("id"); id && *id == "after") after = b.y;
        for (const auto& b : fresh.boxes)
            if (const std::string* id = b.node->attr("id"); id && *id == "after") after_fresh = b.y;
        EXPECT_EQ(after, after_fresh) << img;
        EXPECT_EQ(second.ops.size(), fresh.ops.size()) << img;
        return std::pair<size_t, bool>{made, painted};
    };
    EXPECT_EQ(run("<img src=a.png style='width:40px;height:30px'>"), (std::pair<size_t, bool>{0, true}));
    EXPECT_EQ(run("<img src=a.png width=40 height=30>"), (std::pair<size_t, bool>{0, true}));
    // (Its height from the picture: laid out again.)
    EXPECT_GT(run("<img src=a.png style='width:40px'>").first, 0u);
    EXPECT_GT(run("<img src=b.png>").first, 0u);
}

TEST(Keep, LinksWhoseAttributesMoved) {
    auto doc = parseHtml("<!doctype html><body><p>see <a href='https://example.org/a-long-enough-address'>this one</a></p></body>");
    FixedText text;
    LayoutState state;
    Node* a = doc->body()->children[0]->children[1];
    StyledDocument s(*doc, css::MediaContext{400, 300});
    (void)layoutPage(*doc, s, text, nullptr, 400, 300, nullptr, &state, /*places_only=*/true);
    for (int i = 0; i < 50; ++i) a->attrs.push_back({"data-n" + std::to_string(i), "something"});
    a->attrs[0].value = "https://example.org/another-long-enough-address";
    const auto again = repaintPage(*doc, s, text, nullptr, 400, 300, nullptr, state);
    ASSERT_TRUE(again.has_value());
    ASSERT_EQ(again->links.size(), 1u);
    EXPECT_EQ(again->links[0].href, "https://example.org/another-long-enough-address");
}

// A box painted again has another style than it was laid out with. One made later where
// that one was (memory used again) isn't it: the box isn't kept, with the style it had
// meanwhile, gone by now (naver.com's rolling lines: a crash).
TEST(Keep, StylesWhereAnotherWas) {
    auto doc = parseHtml("<!doctype html><body><section><div id=a style='width:20px;height:20px;background:rgb(1,0,0)'></div></section></body>");
    FixedText text;
    LayoutState state;
    const Node* a = doc->body()->children[0]->children[0];
    StyledDocument s(*doc, css::MediaContext{400, 300});
    ComputedStyle place[2] = {*s.styleOf(a), *s.styleOf(a)};
    const auto lay = [&](int i, uint8_t red) {
        place[i].background = Color{red, 0, 0, 255};
        s.lay(a, 0, std::shared_ptr<const ComputedStyle>(&place[i], [](const ComputedStyle*) {}));
    };
    const auto red = [](const PageLayout& page) {
        for (const PaintOp& op : page.ops)
            if (op.w == 20 && op.h == 20) return static_cast<int>(op.color.r);
        return -1;
    };
    lay(0, 10);
    EXPECT_EQ(red(layoutPage(*doc, s, text, nullptr, 400, 300, nullptr, &state)), 10);
    lay(1, 20);
    const auto again = repaintPage(*doc, s, text, nullptr, 400, 300, nullptr, state);
    ASSERT_TRUE(again.has_value());
    EXPECT_EQ(red(*again), 20);
    lay(0, 30);   // (the first's place)
    EXPECT_EQ(red(layoutPage(*doc, s, text, nullptr, 400, 300, nullptr, &state)), 30);
}

// A masked element whose custom property changes (Daum's countdown ring, --progress in a
// conic-gradient, ~20 times a second): its mask is made anew with each styling, but it
// only paints, so the element is painted again, not laid out.
TEST(Keep, MaskedElementIsPaintedAgain) {
    auto doc = parseHtml("<!doctype html><body><span id=a style='display:inline-block;width:32px;height:32px;--progress:10%;"
                         "background:conic-gradient(red var(--progress), blue 0);mask:radial-gradient(farthest-side,transparent 50%,#000 51%)'></span></body>");
    FixedText text;
    LayoutState state;
    StyledDocument s1(*doc, css::MediaContext{400, 300});
    (void)layoutPage(*doc, s1, text, nullptr, 400, 300, nullptr, &state);
    Node* a = doc->body()->children[0];
    ASSERT_TRUE(a->isElement() && a->attrs.size() == 2);
    std::string& style = a->attrs[1].value;
    style.replace(style.find("10%"), 3, "60%");
    StyledDocument s2(*doc, css::MediaContext{400, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, &s1);
    EXPECT_TRUE(repaintPage(*doc, s2, text, nullptr, 400, 300, nullptr, state).has_value());
}

// Pages changed at random, laid out with what's unchanged kept: every box and everything
// painted as laying them out afresh gives.
TEST(Keep, RandomChangesLayOutAsAfresh) {
    // (FUZZ_SEED and FUZZ_ROUNDS: others, and more.)
    uint32_t seed = std::getenv("FUZZ_SEED") ? static_cast<uint32_t>(std::atoi(std::getenv("FUZZ_SEED"))) : 12345;
    const int rounds = std::getenv("FUZZ_ROUNDS") ? std::atoi(std::getenv("FUZZ_ROUNDS")) : 60;
    size_t kept = 0, skipped = 0, made = 0;
    const auto rnd = [&seed](uint32_t n) {
        seed = seed * 1664525 + 1013904223;
        return (seed >> 8) % n;
    };
    static const char* const kStyles[] = {"", "display:flex", "display:flex;flex-direction:column;height:80px", "display:flex;align-items:center;justify-content:space-between",
        "display:grid;grid-template-columns:1fr 2fr", "display:inline-block;width:60px", "float:left;width:40%", "float:right", "position:absolute;left:5px;right:9px;top:50%",
        "position:relative;top:3px", "margin:10px 5%", "padding:4%", "width:50%", "height:50%", "display:none", "display:contents", "overflow:hidden", "clear:both",
        "display:table", "display:table-cell;vertical-align:middle;height:40px", "text-align:center", "font-size:20px", "min-height:30px;max-width:90px", "display:inline",
        "display:inline-flex", "height:120px;display:grid", "flex:1;min-width:0", "margin-top:-5px", "position:absolute;width:50%;height:50%", "border:1px solid", "column-gap:7px;display:flex;flex-wrap:wrap",
        "opacity:.5;z-index:0;position:relative", "aspect-ratio:2;width:30%", "position:sticky;top:0", "position:absolute;z-index:2;overflow:hidden", "position:relative;z-index:-1", "position:relative;overflow:hidden", "white-space:nowrap;text-overflow:ellipsis;overflow:hidden;width:70px", "text-wrap:balance", "display:list-item"};
    static const char* const kTags[] = {"div", "span", "p", "button", "li", "a", "table", "td", "section", "input", "img"};
    for (int round = 0; round < rounds; ++round) {
        auto doc = parseHtml("<!doctype html><style>.r{color:red}.w{width:30px}.f:hover{width:9px}b::before{content:'q'} .r .w{padding:3px} ul{margin:0}</style><body><div id=top></div></body>");
        std::vector<Node*> all;
        for (Node* c : doc->body()->children)
            if (c->isElement()) all.push_back(c);
        ASSERT_EQ(all.size(), 1u);
        const auto setAttribute = [](Node* n, const char* name, const char* value) {
            for (Attribute& a : n->attrs)
                if (a.name == name) {
                    a.value = value;
                    return;
                }
            n->attrs.push_back({name, value});
        };
        const auto add = [&](Node* parent) {
            Node* n = doc->make(NodeType::Element);
            n->name = kTags[rnd(std::size(kTags))];
            n->ns = Namespace::Html;
            if (rnd(2)) n->attrs.push_back(Attribute{"style", kStyles[rnd(std::size(kStyles))]});
            parent->insertBefore(n, parent->children.empty() || rnd(2) ? nullptr : parent->children[rnd(static_cast<uint32_t>(parent->children.size()))]);
            all.push_back(n);
            if (rnd(3)) {
                Node* t = doc->make(NodeType::Text);
                t->data = rnd(2) ? "some words to wrap " : "word";
                n->insertBefore(t, nullptr);
            }
        };
        for (int i = 0; i < 25; ++i) add(all[rnd(static_cast<uint32_t>(all.size()))]);
        LayoutState state;
        PageLayout a;
        std::unique_ptr<StyledDocument> styles;
        FixedText text;
        for (int step = 0; step < 30; ++step) {
            Node* n = all[rnd(static_cast<uint32_t>(all.size()))];
            switch (rnd(6)) {
                case 0: case 1: setAttribute(n, "style", kStyles[rnd(std::size(kStyles))]); break;
                case 2: setAttribute(n, "class", rnd(2) ? "r" : "w"); break;
                case 3: add(n); break;
                case 4:
                    if (n->parent && n != all[0]) {
                        // Somewhere else, or (as often as not) nowhere.
                        Node* to = all[rnd(static_cast<uint32_t>(all.size()))];
                        bool inside = false;
                        for (Node* p = to; p; p = p->parent) inside = inside || p == n;
                        if (!inside) {
                            n->parent->remove(n);
                            if (rnd(2)) to->insertBefore(n, nullptr);
                        }
                    }
                    break;
                case 5:
                    for (Node* c : n->children)
                        if (c->type == NodeType::Text) c->data += rnd(2) ? "more " : "x";
                    break;
            }
            const float width = step % 11 == 10 ? 500.0f : 400.0f;
            auto next = std::make_unique<StyledDocument>(*doc, css::MediaContext{width, 300}, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
            // (Now and then only its places first, as a script asks.)
            if (step % 7 == 3) a = layoutPage(*doc, *next, text, nullptr, width, 300, nullptr, &state, /*places_only=*/true, &a);
            a = layoutPage(*doc, *next, text, nullptr, width, 300, nullptr, &state, /*places_only=*/false, &a);
            kept += state.kept;
            made += state.made;
            skipped += state.skipped;
            styles = std::move(next);
            const PageLayout b = layoutPage(*doc, *styles, text, nullptr, width, 300);
            if (std::getenv("FUZZ_TELL")) {
                // Which first differs, for finding why; and the page.
                for (size_t i = 0; i < std::min(a.boxes.size(), b.boxes.size()); ++i)
                    if (std::fabs(a.boxes[i].y - b.boxes[i].y) > 0.01 || std::fabs(a.boxes[i].h - b.boxes[i].h) > 0.01 || std::fabs(a.boxes[i].x - b.boxes[i].x) > 0.01 || std::fabs(a.boxes[i].w - b.boxes[i].w) > 0.01) {
                        std::vector<std::pair<const Node*, int>> todo{{doc->body(), 0}};
                        while (!todo.empty()) {
                            const auto [m, d] = todo.back();
                            todo.pop_back();
                            const ElementBox *p = nullptr, *q = nullptr;
                            for (const ElementBox& e : a.boxes) if (e.node == m) p = &e;
                            for (const ElementBox& e : b.boxes) if (e.node == m) q = &e;
                            const std::string* st = m->isElement() ? m->attr("style") : nullptr;
                            std::printf("%*s%s%s {%s}", d * 2, "", m->name.c_str(), m->type == NodeType::Text ? m->data.c_str() : "", st ? st->c_str() : "");
                            if (p && q) {
                                std::printf(" %g,%g %gx%g", q->x, q->y, q->w, q->h);
                                if (p->x != q->x || p->y != q->y || p->w != q->w || p->h != q->h) std::printf("   KEPT %g,%g %gx%g", p->x, p->y, p->w, p->h);
                            }
                            std::printf("\n");
                            for (auto it = m->children.rbegin(); it != m->children.rend(); ++it) todo.push_back({*it, d + 1});
                        }
                        std::printf("at %d %d changed {%s}\n", round, step, n->attr("style") ? n->attr("style")->c_str() : "");
                        break;
                    }
            }
            ASSERT_EQ(a.boxes.size(), b.boxes.size()) << round << " " << step;
            const std::vector<PaintOp> ours = drawn(a), theirs = drawn(b);
            ASSERT_EQ(ours.size(), theirs.size()) << round << " " << step;
            for (size_t i = 0; i < a.boxes.size(); ++i) {
                ASSERT_EQ(a.boxes[i].node, b.boxes[i].node) << round << " " << step;
                const std::string* st = a.boxes[i].node->attr("style");
                ASSERT_NEAR(a.boxes[i].x, b.boxes[i].x, 0.01) << round << " " << step << " " << a.boxes[i].node->name << " " << (st ? *st : "");
                ASSERT_NEAR(a.boxes[i].y, b.boxes[i].y, 0.01) << round << " " << step << " " << a.boxes[i].node->name << " " << (st ? *st : "");
                ASSERT_NEAR(a.boxes[i].w, b.boxes[i].w, 0.01) << round << " " << step << " " << a.boxes[i].node->name << " " << (st ? *st : "");
                ASSERT_NEAR(a.boxes[i].h, b.boxes[i].h, 0.01) << round << " " << step << " " << a.boxes[i].node->name << " " << (st ? *st : "");
            }
            int clips = 0;
            for (const PaintOp& op : a.ops) {
                clips += (op.kind == PaintKind::ClipBegin) - (op.kind == PaintKind::ClipEnd);
                ASSERT_GE(clips, 0);
            }
            ASSERT_EQ(clips, 0);
            for (size_t i = 0; i < ours.size(); ++i) {
                ASSERT_EQ(ours[i].kind, theirs[i].kind) << round << " " << step;
                ASSERT_EQ(ours[i].text, theirs[i].text) << round << " " << step;
                ASSERT_NEAR(ours[i].x, theirs[i].x, 0.01) << round << " " << step;
                ASSERT_NEAR(ours[i].y, theirs[i].y, 0.01) << round << " " << step;
            }
        }
    }
    EXPECT_GT(kept, 1000u);      // (something is)
    EXPECT_GT(skipped, 1000u);
    (void)made;
}

// A gradient border: one colour clipped to the padding box over a gradient to the border box.
// The fill is that box with its corners rounded inside the border (aladin.co.kr's search box
// was a square inside its round gradient).
TEST(Paint, SolidGradientClippedInsideIsRoundedInside) {
    const auto r = layout("<div style='width:200px;height:50px;border-radius:25px;border:1px solid transparent;box-sizing:border-box;"
                          "background-image:linear-gradient(#fff,#fff),linear-gradient(to right,#f00,#00f);"
                          "background-origin:border-box;background-clip:padding-box,border-box'></div>");
    const PaintOp* fill = nullptr;
    const PaintOp* grad = nullptr;
    for (const auto& op : r.page.ops) {
        if (op.kind == PaintKind::Rect && op.color.r == 255 && op.color.g == 255 && op.color.b == 255 && op.w > 100) fill = &op;
        if (op.kind == PaintKind::Gradient) grad = &op;
    }
    ASSERT_NE(fill, nullptr);
    ASSERT_NE(grad, nullptr);
    EXPECT_FLOAT_EQ(fill->w, 198);
    EXPECT_FLOAT_EQ(fill->h, 48);
    EXPECT_FLOAT_EQ(fill->radius, 24);
    EXPECT_FLOAT_EQ(grad->radius, 25);
}

// position: sticky holds what's positioned in it, and (not sticking yet) stays where it is
// (toss.im's headline, absolute at the bottom of a sticky full-screen box, was 7000 px down).
TEST(Positioned, StickyHoldsAbsoluteAndStaysPut) {
    const auto r = layout("<div style='position:relative;height:1000px'><div style='height:30px'></div>"
                          "<div id=s style='position:sticky;top:50px;height:200px'><div id=a style='position:absolute;bottom:0;height:20px;width:10px'></div></div></div>");
    EXPECT_FLOAT_EQ(r.box("s").y, 30);         // not moved down by its top
    EXPECT_FLOAT_EQ(r.box("a").y, 30 + 180);   // at the sticky box's bottom, not the outer box's
}

// Fixed and sticky boxes are pinned: their paint (and boxes) move as the page scrolls, a
// fixed one by all of it, a sticky one from when it reaches its inset till its parent ends.
TEST(Positioned, FixedAndStickyArePinned) {
    const auto r = layout("<div id=f style='position:fixed;top:0;height:50px;width:100px'></div><div style='height:300px'></div>"
                          "<section style='height:1200px'><div id=s style='position:sticky;top:60px;height:40px'></div></section>");
    ASSERT_EQ(r.page.pins.size(), 2u);
    const auto pinOf = [&](const char* id) {
        for (const ElementBox& b : r.page.boxes)
            if (const std::string* v = b.node->attr("id"); v && *v == id) return b.pin;
        return -2;
    };
    const int f = pinOf("f"), st = pinOf("s");
    ASSERT_GE(f, 0);
    ASSERT_GE(st, 0);
    EXPECT_TRUE(r.page.pins[static_cast<size_t>(f)].fixed);
    EXPECT_FALSE(r.page.pins[static_cast<size_t>(st)].fixed);
    const auto at = [&](float scroll) { return pinShifts(r.page.pins, scroll); };
    EXPECT_FLOAT_EQ(at(600)[static_cast<size_t>(f)].y, 600);
    EXPECT_FLOAT_EQ(at(0)[static_cast<size_t>(st)].y, 0);                  // not reached yet
    EXPECT_FLOAT_EQ(at(600)[static_cast<size_t>(st)].y, 600 + 60 - 300);   // stuck 60 px down
    EXPECT_FLOAT_EQ(at(5000)[static_cast<size_t>(st)].y, 1200 - 40);       // no further than its section
    int begins = 0, ends = 0;
    for (const PaintOp& op : r.page.ops) {
        begins += op.kind == PaintKind::PinBegin;
        ends += op.kind == PaintKind::PinEnd;
    }
    EXPECT_EQ(begins, 2);
    EXPECT_EQ(ends, 2);
}

// overflow: auto: what's in the box is pinned to it, and moves as the box is scrolled; the box
// itself, and what it's cut to, don't.
namespace {
int pinOfBox(const Result& r, const char* id) {
    for (const ElementBox& b : r.page.boxes)
        if (const std::string* v = b.node->attr("id"); v && *v == id) return b.pin;
    return -2;
}
}  // namespace
TEST(Scrolling, ABoxThatHidesTheRestScrollsOnceAScriptDoes) {
    const char* row = "<div id=row style='overflow:hidden;width:200px;height:100px'><div style='width:600px;height:100px'></div></div>";
    EXPECT_TRUE(layout(row).page.pins.empty());
    const auto r = layout(row, 400, "row");
    ASSERT_EQ(r.page.pins.size(), 1u);
    EXPECT_FLOAT_EQ(r.page.pins[0].maxLeft(), 400);
    EXPECT_FALSE(r.page.pins[0].across || r.page.pins[0].down);   // (not by the user)
    EXPECT_TRUE(layout("<div id=row style='width:200px;height:100px'><div style='width:600px;height:100px'></div></div>", 400, "row").page.pins.empty());
}
TEST(Scrolling, WhatsInABoxMovesInIt) {
    const auto r = layout("<div style='height:50px'></div><div id=box style='overflow:auto;width:200px;height:100px;border:5px solid;padding:10px'>"
                          "<div id=in style='height:400px;width:300px'></div></div><div id=after style='height:20px'></div>");
    ASSERT_EQ(r.page.pins.size(), 1u);
    const Pin& p = r.page.pins[0];
    ASSERT_TRUE(p.scroller);
    EXPECT_EQ(*p.scroller->attr("id"), "box");
    EXPECT_TRUE(p.across && p.down);
    EXPECT_FLOAT_EQ(p.y, 55);
    EXPECT_FLOAT_EQ(p.h, 120);
    EXPECT_FLOAT_EQ(p.w, 220);
    EXPECT_FLOAT_EQ(p.content_h, 420);   // (its padding above and under)
    EXPECT_FLOAT_EQ(p.content_w, 320);
    EXPECT_FLOAT_EQ(p.maxTop(), 300);
    EXPECT_EQ(pinOfBox(r, "box"), -1);
    EXPECT_EQ(pinOfBox(r, "in"), 0);
    EXPECT_EQ(pinOfBox(r, "after"), -1);
    EXPECT_FLOAT_EQ(r.box("after").y, 180);
    const auto by = [&](float x, float y) { return pinShifts(r.page.pins, 30, [=](const Node*) { return Shift{x, y}; })[0]; };
    EXPECT_EQ(by(0, 0), (Shift{0, 0}));   // (the page's own scrolling moves it no otherwise)
    EXPECT_EQ(by(40, 120), (Shift{-40, -120}));
    EXPECT_EQ(by(9999, 9999), (Shift{-100, -300}));
    EXPECT_EQ(by(-5, -5), (Shift{0, 0}));
}

// How far across a page goes, which a frame scrolls it by: what's wider than it, not what's cut
// off, in a box of its own that scrolls, or fixed.
TEST(Scrolling, HowFarAcrossAPageGoes) {
    const auto reach = [](const std::string& html) {
        const auto r = layout(html);
        return reachAcross(r.page, *r.doc, *r.styles);
    };
    EXPECT_FLOAT_EQ(reach("<p>short</p>"), 400);
    EXPECT_FLOAT_EQ(reach("<div style='width:900px;height:10px'></div>"), 900);
    EXPECT_FLOAT_EQ(reach("<div style='position:absolute;left:500px;width:100px;height:10px'></div>"), 600);
    EXPECT_FLOAT_EQ(reach("<div style='position:absolute;left:-500px;width:100px;height:10px'></div>"), 400);
    EXPECT_FLOAT_EQ(reach("<div style='overflow:hidden'><div style='width:900px;height:10px'></div></div>"), 400);
    EXPECT_FLOAT_EQ(reach("<div style='overflow:auto'><div style='width:900px;height:10px'></div></div>"), 400);
    EXPECT_FLOAT_EQ(reach("<div style='position:fixed;left:0;top:0;width:900px;height:10px'></div>"), 400);
    EXPECT_GT(reach("<div style='white-space:nowrap'>" + std::string(200, 'x') + "</div>"), 900);
    // (The body's own hiding is the window's: a script may still go there.)
    EXPECT_FLOAT_EQ(reach("<style>body{overflow-x:hidden}</style><div style='width:900px;height:10px'></div>"), 900);
}

// Which ways: each by its own property; hidden only cuts. What fits needn't scroll.
TEST(Scrolling, WhichWaysAndWhatFits) {
    const auto r = layout("<div style='overflow-x:hidden;overflow-y:auto;height:50px'><p style='height:90px;margin:0'></p></div>"
                          "<div style='overflow:auto hidden;height:50px'></div><div style='overflow:hidden;height:5px'><p style='height:90px'></p></div>"
                          "<div style='overflow:auto'>one line</div>");
    ASSERT_EQ(r.page.pins.size(), 3u);
    EXPECT_FALSE(r.page.pins[0].across);
    EXPECT_TRUE(r.page.pins[0].down);
    EXPECT_FLOAT_EQ(r.page.pins[0].maxTop(), 40);
    EXPECT_TRUE(r.page.pins[1].across);
    EXPECT_FALSE(r.page.pins[1].down);
    EXPECT_FLOAT_EQ(r.page.pins[2].maxTop(), 0);
    EXPECT_FLOAT_EQ(r.page.pins[2].maxLeft(), 0);
}

// What's in it out of its view doesn't make the page longer; what a box in it cuts off
// doesn't make the box's longer.
TEST(Scrolling, WhatsCutIsntCounted) {
    const auto r = layout("<div style='overflow:auto;height:100px'><div style='overflow:hidden;height:150px'><div style='height:9000px'></div></div>"
                          "<div style='position:relative'><div style='position:absolute;top:0;height:8000px;width:5px'></div></div></div>");
    ASSERT_EQ(r.page.pins.size(), 1u);
    EXPECT_FLOAT_EQ(r.page.pins[0].content_h, 8150);
    EXPECT_LT(r.page.height, 2000);
}

// Positioned boxes are painted later, and still in the box that scrolls them (each time
// inside its clip); one whose containing block is outside it stays where it is.
TEST(Scrolling, PositionedBoxesMoveWithTheirs) {
    const auto r = layout("<div style='overflow:auto;height:100px' id=box><div style='height:500px;position:relative'>"
                          "<div id=a style='position:absolute;top:30px;width:9px;height:9px;background:red'></div>"
                          "<div id=rel style='position:relative;z-index:2;height:9px;background:red'></div></div>"
                          "<div id=out style='position:absolute;top:3px;width:9px;height:9px;background:red'></div>"
                          "<div id=fix style='position:fixed;top:3px;width:9px;height:9px;background:red'></div></div>");
    const int box = pinOfBox(r, "a");
    ASSERT_GE(box, 0);
    EXPECT_TRUE(r.page.pins[static_cast<size_t>(box)].scroller);
    EXPECT_EQ(pinOfBox(r, "rel"), box);
    EXPECT_EQ(pinOfBox(r, "out"), -1);
    ASSERT_GE(pinOfBox(r, "fix"), 0);
    EXPECT_TRUE(r.page.pins[static_cast<size_t>(pinOfBox(r, "fix"))].fixed);
    int pins = 0, clips = 0;
    for (const PaintOp& op : r.page.ops) {
        if (op.kind == PaintKind::PinBegin) {
            ++pins;
            if (op.pin == box) EXPECT_GT(clips, 0);
        }
        if (op.kind == PaintKind::ClipBegin) {
            ++clips;
            EXPECT_EQ(op.pin, -1);   // (the box doesn't move with what's in it)
        }
        pins -= op.kind == PaintKind::PinEnd;
        clips -= op.kind == PaintKind::ClipEnd;
        ASSERT_GE(pins, 0);
        ASSERT_GE(clips, 0);
    }
    EXPECT_EQ(pins, 0);
    EXPECT_EQ(clips, 0);
}

// One in another: each by its own, and a sticky heading sticks to the top of the box it's in.
TEST(Scrolling, OneInAnotherAndSticky) {
    const auto r = layout("<div id=outer style='overflow:auto;height:200px;margin-top:40px'><div style='height:60px'></div>"
                          "<div id=inner style='overflow:auto;height:100px'><div id=head style='position:sticky;top:0;height:10px'></div><div id=in style='height:300px'></div></div>"
                          "<div style='height:600px'></div></div>");
    const int in = pinOfBox(r, "in"), outer = pinOfBox(r, "inner"), head = pinOfBox(r, "head");
    ASSERT_TRUE(in >= 0 && outer >= 0 && head >= 0 && in != outer);
    const auto shifts = pinShifts(r.page.pins, 0, [&](const Node* n) { return Shift{0, *n->attr("id") == "outer" ? 50.0f : 70.0f}; });
    EXPECT_FLOAT_EQ(shifts[static_cast<size_t>(outer)].y, -50);
    EXPECT_FLOAT_EQ(shifts[static_cast<size_t>(in)].y, -120);
    EXPECT_FLOAT_EQ(shifts[static_cast<size_t>(head)].y, -50);   // where the inner box's top is
    EXPECT_FLOAT_EQ(r.page.pins[static_cast<size_t>(outer)].content_h, 760);
}

// A gap's percentage is of the container (hyundai.com's header, gap: 0 12.8%, had its menu
// against its logo).
TEST(Flex, PercentageGap) {
    const auto r = layout("<div style='display:flex;width:1000px;gap:0 10%'><div id=a style='width:100px;height:20px'></div><div id=b style='width:100px;height:20px'></div></div>"
                          "<div style='display:grid;width:1000px;grid-template-columns:100px 100px;column-gap:5%'><div style='height:5px'></div><div id=c style='height:5px'></div></div>");
    EXPECT_FLOAT_EQ(r.box("b").x, 200);
    EXPECT_FLOAT_EQ(r.box("c").x, 150);
}

// align-content on a block: its content in the middle of its height (kt.com's banner buttons'
// labels sat at their tops).
TEST(Block, AlignContentCenters) {
    const auto r = layout("<div id=a style='height:100px;align-content:center'><div id=k style='height:20px'></div></div>"
                          "<div style='height:100px;align-content:end'><div id=e style='height:20px'></div></div>");
    EXPECT_FLOAT_EQ(r.box("k").y, 40);
    EXPECT_FLOAT_EQ(r.box("e").y, 100 + 80);
}

// An absolutely positioned picture's percentage min- and max-heights are of its containing
// block too, and the picture takes them (gsshop.com's banners: height 0, min-height 100% of a
// box whose height is its padding-top, were 0 tall).
TEST(Positioned, AbsolutePictureMinHeightPercent) {
    const auto r = layout("<div style='width:300px'><figure style='display:block;position:relative;margin:0;padding-top:100%'>"
                          "<img id=i width=10 height=10 style='position:absolute;top:0;left:0;width:0;height:0;min-width:100%;min-height:100%;max-height:100%'></figure></div>");
    EXPECT_FLOAT_EQ(r.box("i").w, 300);
    EXPECT_FLOAT_EQ(r.box("i").h, 300);
}

// min-height and max-height bound a picture in the flow, which keeps its shape when its
// width is auto (numpy.org's logo, max-height: .8em, was as large as it had room for).
TEST(Replaced, MinAndMaxHeightBoundAPicture) {
    // wide.png is 200 by 100.
    const auto r = layout("<style>body{margin:0}</style><div>"
                          "<img id=a src=wide.png style='max-height:20px'>"
                          "<img id=b src=wide.png style='min-height:150px'>"
                          "<img id=c src=wide.png style='width:100px;max-height:20px'>"
                          "<img id=d src=wide.png style='max-width:50px;min-height:40px'></div>"
                          "<div style='height:80px'><img id=e src=wide.png style='max-height:50%'></div>"
                          "<div><img id=f src=wide.png style='max-height:50%'></div>");
    EXPECT_FLOAT_EQ(r.box("a").w, 40);
    EXPECT_FLOAT_EQ(r.box("a").h, 20);
    EXPECT_FLOAT_EQ(r.box("b").w, 300);
    EXPECT_FLOAT_EQ(r.box("b").h, 150);
    EXPECT_FLOAT_EQ(r.box("c").w, 100);   // a width given: not kept in shape
    EXPECT_FLOAT_EQ(r.box("c").h, 20);
    EXPECT_FLOAT_EQ(r.box("d").w, 50);
    EXPECT_FLOAT_EQ(r.box("d").h, 40);
    EXPECT_FLOAT_EQ(r.box("e").w, 80);
    EXPECT_FLOAT_EQ(r.box("e").h, 40);
    EXPECT_FLOAT_EQ(r.box("f").h, 100);   // of a height that isn't known: none
}

// A table given a width is still as wide as its columns need, for the cell it's in too
// (vim.org's sidebar lay over the page).
TEST(Table, ANestedTableIsAtLeastItsContent) {
    const auto r = layout("<style>body{margin:0}table{border-spacing:0}td{padding:0}</style><table style='width:600px'><tr>"
                          "<td id=a><table style='width:100px'><tr><td><div style='width:150px'>x</div></td></tr></table></td>"
                          "<td id=b style='width:100%'>y</td></tr></table>");
    EXPECT_FLOAT_EQ(r.box("a").w, 150);
    EXPECT_FLOAT_EQ(r.box("b").x, 150);
}

// A cell's vertical-align is not its loose text's.
TEST(Table, MiddleCellsLooseTextStaysOnItsLine) {
    const auto r = layout("<style>body{margin:0}table{border-spacing:0}td{padding:0;line-height:20px;vertical-align:middle}</style>"
                          "<table><tr><td id=a>a<div id=b>x</div></td></tr></table>");
    EXPECT_FLOAT_EQ(r.box("b").y, 20);
    EXPECT_FLOAT_EQ(r.box("a").h, 40);
}

// A table after a float goes beside it, or below when it doesn't fit there.
TEST(Table, GoesBesideAFloat) {
    const auto r = layout("<style>body{margin:0}table{border-spacing:0}td{padding:0}</style>"
                          "<div style='width:300px'><div style='float:left;width:100px;height:50px'></div>"
                          "<table id=a><tr><td>x</td></tr></table></div>"
                          "<div style='clear:both;width:300px'><div style='float:left;width:100px;height:50px'></div>"
                          "<table id=b style='width:250px'><tr><td>x</td></tr></table></div>");
    EXPECT_FLOAT_EQ(r.box("a").x, 100);
    EXPECT_FLOAT_EQ(r.box("a").y, 0);
    EXPECT_FLOAT_EQ(r.box("b").x, 0);
    EXPECT_FLOAT_EQ(r.box("b").y, 100);
}

// The half of the leading above a line's text is a whole number of pixels, the rest is
// below it (xfce.org's news items were half a pixel too tall).
TEST(Inline, LeadingAboveIsWholePixels) {
    const auto r = layout("<style>body{margin:0}</style><div id=a style='font-size:16px;line-height:22px'>a<span style='font-size:12px;line-height:23px'>b</span></div>");
    // 16px in 22: 12 and 3 above, 7 below; 12px in 23: 9 and 5 (of 5.5) above, 9 below.
    // 15 above and 9 below (23.5 with the halves kept).
    EXPECT_FLOAT_EQ(r.box("a").h, 24);
}

// A box that's a stacking context without being positioned (a transform, opacity) paints
// with the positioned ones, in tree order: over an earlier positioned sibling's content
// (gsshop.com's banner text, moved over its picture by translate3d(-100%)).
TEST(Paint, UnpositionedStackingContextPaintsWithThePositioned) {
    const auto r = layout("<style>body{margin:0}</style><div style='position:relative;width:50px;height:50px'>"
                          "<div style='position:absolute;top:0;left:0;width:50px;height:50px;background:red'></div></div>"
                          "<div style='width:50px;height:50px;background:blue;transform:translateY(-50px)'></div>"
                          "<div style='width:50px;height:50px;background:lime;opacity:0.5'></div>");
    std::vector<int> order;   // 0 red, 1 blue, 2 lime
    for (const PaintOp& op : r.page.ops)
        if (op.kind == PaintKind::Rect) order.push_back(op.color.r == 255 ? 0 : op.color.b == 255 ? 1 : 2);
    EXPECT_EQ(order, (std::vector<int>{0, 1, 2}));
}

// A positioned box that's scaled paints its positioned descendants inside its scale, in tree
// order with what else is inside it: a picture absolutely positioned in it goes under later
// text moved over it (gsshop.com's banners, in scaled z-index:1 slides).
TEST(Paint, ScaledPositionedPaintsItsPositionedInsideItsTransform) {
    const auto r = layout("<style>body{margin:0}</style><div style='position:relative;z-index:1;width:100px;transform:scale(0.5)'>"
                          "<div style='position:relative;height:50px'><div style='position:absolute;inset:0;background:red'></div></div>"
                          "<div style='height:50px;background:blue;transform:translateY(-50px)'></div></div>");
    std::vector<std::string> seq;
    for (const PaintOp& op : r.page.ops) {
        if (op.kind == PaintKind::TransformBegin) seq.push_back("begin");
        else if (op.kind == PaintKind::TransformEnd) seq.push_back("end");
        else if (op.kind == PaintKind::Rect) seq.push_back(op.color.r == 255 ? "red" : "blue");
    }
    EXPECT_EQ(seq, (std::vector<std::string>{"begin", "red", "blue", "end"}));
}

// A picture with a width of its own doesn't shrink below it as a flex item, nor does an
// absolutely positioned box with no room go narrower than its content's narrowest
// (weather.go.kr's map markers: an icon of width 24px in a flex span, in an absolute box in
// one of no width, were 0 wide).
TEST(Flex, PictureKeepsItsWidthWithNoRoom) {
    const auto r = layout("<div style='position:relative;width:300px;height:60px'><div style='position:absolute'>"
                          "<div id=d style='position:absolute;display:flex;flex-direction:column'><span id=s style='display:flex'>"
                          "<img id=i width=64 height=64 style='display:inline-block;width:24px;max-width:none'></span></div></div></div>"
                          "<div style='width:0'><span id=z style='display:flex'><img id=j width=64 height=64 style='width:24px'></span></div>");
    EXPECT_FLOAT_EQ(r.box("i").w, 24);
    EXPECT_FLOAT_EQ(r.box("s").w, 24);
    EXPECT_FLOAT_EQ(r.box("d").w, 24);
    EXPECT_FLOAT_EQ(r.box("j").w, 24);   // overflowing its 0-wide row, as in a browser
    EXPECT_FLOAT_EQ(r.box("z").w, 0);
}

// A text field takes the page's line-height, as Chrome's does (weather.go.kr's search
// field, line-height 47px, was a line of its font tall).
TEST(Forms, InputTakesLineHeight) {
    const auto r = layout("<input id=a style='line-height:47px;font-size:18px;border:0;padding:0;display:block'>");
    EXPECT_FLOAT_EQ(r.box("a").h, 47);
}

// vertical-align inside a raised inline goes from where that inline is: shifts add up, and
// text-bottom is the inline's own text bottom (weather.go.kr's ℃ and thermometer).
TEST(Inline, VerticalAlignInsideARaisedInline) {
    const auto r = layout("<div style='font-size:40px;line-height:60px'>x<span style='font-size:20px;vertical-align:super'>"
                          "<b id=a style='display:inline-block;width:5px;height:5px'></b>"
                          "<b id=b style='display:inline-block;width:5px;height:5px;vertical-align:super'></b>"
                          "<b id=c style='display:inline-block;width:5px;height:26px;vertical-align:text-bottom'></b></span>"
                          "<b id=d style='display:inline-block;width:5px;height:5px'></b></div>");
    const float raised = r.box("d").y - r.box("a").y;
    EXPECT_GT(raised, 5);                                  // the span's own super
    EXPECT_GT(r.box("a").y - r.box("b").y, 5);             // and a super inside it, on top of that
    EXPECT_LT(r.box("c").y + r.box("c").h, r.box("d").y + 5 + 2);   // its bottom at the span's text bottom, raised
}

// A picture of a percentage height in a flex box with a height of its own is measured as
// wide as that height makes it (lottecinema.co.kr's age badges, an <svg> of height 100% in
// a 14px icon, made their absolutely positioned row the poster's whole width).
TEST(Flex, PercentHeightPictureMeasuredByItsBoxHeight) {
    const auto r = layout("<div style='position:relative;width:160px;height:100px'><div id=l style='position:absolute;left:8px;display:inline-flex'>"
                          "<i id=i style='display:inline-flex;height:14px'><svg viewBox='0 0 126 126' style='width:auto;height:100%'></svg></i></div></div>");
    EXPECT_FLOAT_EQ(r.box("i").w, 14);
    EXPECT_FLOAT_EQ(r.box("l").w, 14);
}

// A hidden input stays hidden whatever the page says, as Chrome's UA sheet makes it
// (korea.kr's header, display: inline-block on its inputs, showed a column of them).
TEST(Forms, HiddenInputStaysHidden) {
    const auto r = layout("<style>input{display:inline-block;width:200px}</style><div id=d><input type=hidden value=ALL><input type=HIDDEN value=Y></div>");
    EXPECT_FLOAT_EQ(r.box("d").h, 0);
}

// Lines cut by -webkit-line-clamp when the font is taller than the line (its text starts
// above the line's top): korea.kr's Noto Sans KR at line-height 1.4 wasn't cut at all.
TEST(Text, LineClampWithAFontTallerThanItsLines) {
    const auto r = layout("<div id=c style=\"display:-webkit-box;-webkit-box-orient:vertical;-webkit-line-clamp:2;overflow:hidden;"
                          "font-size:20px;line-height:14px;width:40px\">aa bb cc dd ee</div>");
    EXPECT_FLOAT_EQ(r.box("c").h, 28);
}

// A line may break after an ellipsis, keep-all or not (joongang.co.kr's headlines).
TEST(Text, BreaksAfterAnEllipsis) {
    const auto r = layout("<div id=a style=\"width:30px;word-break:keep-all\">ab\xE2\x80\xA6" "cdefgh</div>"
                          "<div id=b style=\"width:30px\">ab\xE2\x80\xA6" "cdefgh</div>");
    EXPECT_FLOAT_EQ(r.box("a").h, 20);   // "ab…" / "cdefgh"
    EXPECT_FLOAT_EQ(r.box("b").h, 20);
}

// An iframe given only a width keeps its default 150px height (no 2:1 shape).
TEST(Replaced, IframeHasNoAspectRatio) {
    const auto r = layout("<iframe id=f style=\"width:970px;border:0\"></iframe>", 1000);
    EXPECT_FLOAT_EQ(r.box("f").w, 970);
    EXPECT_FLOAT_EQ(r.box("f").h, 150);
}

// An inline-block (or float) with aspect-ratio and a fixed height takes its width from
// them, empty or not (news.naver.com's subscribe buttons' ::before was 0 wide).
TEST(Block, AspectRatioWidthFromHeightWhenShrinkWrapped) {
    const auto r = layout("<div><span id=a style=\"display:inline-block;aspect-ratio:2;height:20px\"></span></div>"
                          "<div id=f style=\"float:left;aspect-ratio:3;height:10px\"></div>");
    EXPECT_FLOAT_EQ(r.box("a").w, 40);
    EXPECT_FLOAT_EQ(r.box("f").w, 30);
}

// An absolutely positioned box with aspect-ratio takes its width from a percentage height,
// or from what its offsets leave, and its height from a width (YouTube's video previews, in a box 0 wide, never showed
// their pictures). The sizes are Chromium's.
TEST(Block, AspectRatioWidthOfAPositionedBox) {
    struct Case { const char* style; float x, y, w, h; };
    const Case cases[] = {
        {"height:50%", 0, 0, 200, 100},
        {"height:calc(100% + 2px)", 0, 0, 404, 202},
        {"top:10px;bottom:30px", 0, 10, 320, 160},
        {"top:10px;bottom:30px;right:5px;padding:10px;border:5px solid", 205, 10, 290, 160},
        {"height:50%;padding:10px;border:5px solid;box-sizing:border-box", 0, 0, 200, 100},
        {"top:10px;bottom:30px;padding:10px;border:5px solid;box-sizing:border-box", 0, 10, 320, 160},
        {"height:50%;max-width:60px", 0, 0, 60, 100},
        {"height:50%;width:40px", 0, 0, 40, 100},
        {"inset:10px", 10, 10, 480, 240},
        {"inset:10px;height:100%", 10, 10, 400, 200},
        {"inset:10px;width:50%", 10, 10, 250, 125},
        {"inset:0;margin:auto;width:100px", 200, 75, 100, 50},
        {"top:10px;bottom:30px;width:100px", 0, 10, 100, 50},
        {"top:10px;bottom:30px;width:fit-content", 0, 10, 320, 160},
        {"height:50%;left:10px;right:10px", 10, 0, 200, 100},
        {"height:100px;left:10px;right:10px", 10, 0, 200, 100},
        {"left:0", 0, 0, 0, 0},
        {"height:50%;width:fit-content", 0, 0, 200, 100},
    };
    for (const Case& c : cases) {
        const auto r = layout("<div style='position:relative;width:500px;height:200px'><div id=t style='position:absolute;aspect-ratio:2;" + std::string(c.style) + "'></div></div>");
        const auto b = r.box("t");
        EXPECT_NEAR(b.x, c.x, 0.01) << c.style;
        EXPECT_NEAR(b.y, c.y, 0.01) << c.style;
        EXPECT_NEAR(b.w, c.w, 0.01) << c.style;
        EXPECT_NEAR(b.h, c.h, 0.01) << c.style;
    }
}

TEST(Lines, UnitlessCalcLineHeightIsAFactor) {
    // Tailwind 4's `--text-base--line-height: calc(1.5)`: so many times the font size,
    // inherited as the number (nodejs.org's paragraphs were 1.5px a line, overprinted).
    const auto r = layout("<p id=p style='margin:0;font-size:10px;line-height:calc(1.5)'>a<br>b</p>"
                          "<div style='line-height:calc(3 / 2)'><p id=q style='margin:0;font-size:20px'>a<br>b</p></div>"
                          "<p id=r style='margin:0;font-size:10px;line-height:calc(5px * 3)'>a<br>b</p>");
    EXPECT_FLOAT_EQ(r.box("p").h, 30);
    EXPECT_FLOAT_EQ(r.box("q").h, 60);
    EXPECT_FLOAT_EQ(r.box("r").h, 30);
}

TEST(Grid, KeptWhiteSpaceBetweenItemsIsNoItem) {
    // nodejs.org's code: a grid <code> in a <pre>, its lines spans with newlines between.
    // The newlines alone are no rows (each was one, every line twice as tall); text with
    // something in it still is an item.
    const auto r = layout("<pre style='margin:0'><code id=g style='display:grid'><span>one</span>\n<span>two</span>\n<span>three</span></code></pre>"
                          "<pre style='margin:0'><code id=f style='display:flex;flex-direction:column'><span>one</span>\n<span>two</span></code></pre>"
                          "<pre style='margin:0'><code id=t style='display:grid'><span>one</span> text\n<span>two</span></code></pre>");
    EXPECT_FLOAT_EQ(r.box("g").h, 30);
    EXPECT_FLOAT_EQ(r.box("f").h, 20);
    EXPECT_FLOAT_EQ(r.box("t").h, 30);
}

TEST(Positioned, UnsizedSvgTakesTheRoomItsOffsetsLeave) {
    // nodejs.org's backdrop: an <svg> with only a viewBox, `inset: 0; margin: auto`, is as
    // wide as the room (not 300, its default) and as tall as its shape makes that, centred.
    const auto r = layout("<div style='position:relative;width:300px;height:300px'>"
                          "<svg id=s viewBox='0 0 200 100' style='position:absolute;inset:0;margin:auto'></svg>"
                          "<svg id=m viewBox='0 0 200 100' style='position:absolute;inset:0;margin:auto;max-width:100px'></svg>"
                          "<svg id=l viewBox='0 0 200 100' style='position:absolute;left:50px;top:0'></svg></div>");
    EXPECT_FLOAT_EQ(r.box("s").w, 300);
    EXPECT_FLOAT_EQ(r.box("s").h, 150);
    EXPECT_FLOAT_EQ(r.box("s").y, 75);
    EXPECT_FLOAT_EQ(r.box("m").w, 100);
    EXPECT_FLOAT_EQ(r.box("m").x, 100);
    EXPECT_FLOAT_EQ(r.box("l").w, 250);
}

TEST(Background, ClippedToTheTextFillsTheText) {
    // background-clip: text, the text transparent: no box of the gradient behind it, the
    // text filled with it (nodejs.org's heading was a dark box). -webkit-text-fill-color
    // fills text over `color`, and is inherited.
    const auto r = layout("<h1 id=h style='margin:0;width:200px;background-image:linear-gradient(90deg,red,blue);"
                          "-webkit-background-clip:text;-webkit-text-fill-color:transparent'>Title <span>more</span></h1>"
                          "<p style='color:green;-webkit-text-fill-color:#ff8000'>fill <b>bold</b></p>"
                          "<div style='background:linear-gradient(red,blue)'>plain</div>");
    int gradients = 0, filled = 0;
    std::vector<Color> fills;
    for (const PaintOp& op : r.page.ops) {
        if (op.kind == PaintKind::Gradient) ++gradients;
        if (op.kind != PaintKind::Text) continue;
        if (op.text.find("Title") != std::string::npos || op.text.find("more") != std::string::npos) {
            ASSERT_TRUE(op.gradient);
            EXPECT_FLOAT_EQ(op.gw, 200);
            ++filled;
        } else if (op.text.find("fill") != std::string::npos || op.text.find("bold") != std::string::npos) {
            EXPECT_FALSE(op.gradient);
            fills.push_back(op.color);
        }
    }
    EXPECT_GE(filled, 1);
    EXPECT_EQ(gradients, 1);   // the plain div's only
    ASSERT_GE(fills.size(), 1u);
    for (const Color& c : fills) EXPECT_EQ((int)c.r * 65536 + c.g * 256 + c.b, 0xff8000);
}

TEST(Block, AnInlineHoldingBlocksTakesNoRoomForItsFrame) {
    // netbsd.org's menu: lists made `display: initial` (inline) in block items, with
    // padding-bottom: 4.5em, left a big gap after each section; an inline's padding, border
    // and margins move none of the blocks inside it (Chromium).
    const auto r = layout("<ul id=o style='margin:0;padding:0 0 40px;list-style:none'><li style='display:block'>Home"
                          "<ul id=i style='display:initial;margin:0;padding:0 0 40px'><li id=b style='display:block'>one</li></ul></li>"
                          "<li id=d style='display:block'>About</li></ul>"
                          "<span id=s style='padding:30px 10px;margin:20px;border-top:5px solid'>x<div id=k>block</div>y</span>");
    EXPECT_FLOAT_EQ(r.box("b").y, 10);
    EXPECT_FLOAT_EQ(r.box("d").y, 20);
    EXPECT_FLOAT_EQ(r.box("o").h, 70);
    EXPECT_FLOAT_EQ(r.box("k").x, 0);
    EXPECT_FLOAT_EQ(r.box("k").w, 400);
}

// A size of calc(100% - 16px) (100% and -16px) is no negative size: in the shorthand too,
// it's that wide (svelte.dev's logo was such a size and wasn't drawn). A plain negative
// one is still refused.
TEST(Background, CalcSizeWithANegativePartIsASize) {
    const auto width = [](const PageLayout& page) {
        for (const PaintOp& op : page.ops)
            if (op.kind == PaintKind::Image && op.text == "column.png") return op.w;
        return -1.0f;
    };
    auto r = layout("<div style='width:200px;height:30px;background:url(column.png) no-repeat 0 50% / calc(100% - 16px) auto'></div>");
    EXPECT_FLOAT_EQ(width(r.page), 184);
    r = layout("<div style='width:200px;height:30px;background:url(column.png) no-repeat;background-size:calc(100% - 16px) auto'></div>");
    EXPECT_FLOAT_EQ(width(r.page), 184);
    r = layout("<div style='width:200px;height:30px;background:url(column.png) no-repeat 0 0 / -16px auto'></div>");
    EXPECT_FLOAT_EQ(width(r.page), -1);
}

// background-clip: text on an inline (vuejs.org's "Progressive" <span>): its text filled
// with its gradient, over its own box (not the line's), no box of the gradient painted; text
// outside it as it was.
TEST(Background, AnInlineClippedToItsTextFillsItsText) {
    const auto r = layout("<h1 style='margin:0;font-size:20px'>The <span id=s style='-webkit-text-fill-color:transparent;"
                          "background:-webkit-linear-gradient(315deg,#42d392 25%,#647eff);-webkit-background-clip:text;background-clip:text'>"
                          "Progressive</span> one</h1>");
    int gradients = 0, filled = 0, plain = 0;
    for (const PaintOp& op : r.page.ops) {
        if (op.kind == PaintKind::Gradient) ++gradients;
        if (op.kind != PaintKind::Text) continue;
        if (op.text.find("Progressive") != std::string::npos) {
            ASSERT_TRUE(op.gradient);
            EXPECT_NEAR(op.gx, op.x, 1);
            EXPECT_NEAR(op.gw, op.w, 1);
            ++filled;
        } else {
            EXPECT_FALSE(op.gradient);
            EXPECT_EQ(op.color.a, 255);
            ++plain;
        }
    }
    EXPECT_EQ(filled, 1);
    EXPECT_GE(plain, 1);
    EXPECT_EQ(gradients, 0);
}

// An <svg width="100%" height="100%" viewBox=...> sized height: 48px; width: auto takes its
// viewBox's shape, in a flex row too (deno.com's logo was 2:1, from the 300x150 default, and
// "Products" sat on its wordmark). Width and height that are lengths still give the shape.
TEST(Replaced, SvgWithPercentSizesTakesItsViewBoxShape) {
    const auto r = layout("<div style='display:flex'><svg id=a width='100%' height='100%' viewBox='0 0 1025 331' style='height:48px;width:auto'></svg></div>"
                          "<div style='display:flex'><svg id=b width='200' height='100' viewBox='0 0 1025 331' style='height:48px;width:auto'></svg></div>");
    EXPECT_NEAR(r.box("a").w, 48.0f * 1025 / 331, 0.5);
    EXPECT_NEAR(r.box("b").w, 96, 0.5);
}

// An <img>'s width and height by HTML's rules for dimension values: the leading number,
// a percentage if % follows, anything else after it ignored (kde.org's banner picture,
// height=72px, was its full size).
TEST(Replaced, DimensionAttributesTakeTheirLeadingNumber) {
    const auto r = layout("<div style='width:400px'><img id=a src=x.png height=72px width=' 30.5em'>"
                          "<img id=b src=x.png width='50%x' height=abc><img id=c src=x.png width=40 height=20></div>");
    EXPECT_FLOAT_EQ(r.box("a").h, 72);
    EXPECT_FLOAT_EQ(r.box("a").w, 30.5f);
    EXPECT_FLOAT_EQ(r.box("b").w, 200);
    EXPECT_FLOAT_EQ(r.box("c").w, 40);
    EXPECT_FLOAT_EQ(r.box("c").h, 20);
}

// A positioned picture with a shape but no size (an SVG with only a viewBox), height:24px:
// as wide as its shape says, not 0; and its max-width: 44% of its containing block, not of
// its own box again (docker.com's logos were 0, then 44% of themselves).
TEST(Replaced, PositionedPictureKeepsItsShapeAndItsMaxWidth) {
    struct Shapes : ImageSizes {
        std::optional<std::pair<float, float>> imageSize(const std::string&) override { return std::nullopt; }
        std::optional<float> imageRatio(const std::string& src) override {
            if (src == "logo.svg") return 3.36f;
            return std::nullopt;
        }
    } images;
    auto doc = parseHtml("<div style='position:relative;width:232px;height:40px'><img id=a src=logo.svg style='position:absolute;top:0;left:0;height:24px'></div>"
                         "<div style='position:relative;width:232px;height:40px'><img id=b src=logo.svg style='position:absolute;inset:0;margin:auto;height:24px;max-width:44%'></div>"
                         "<div style='position:relative;width:100px;height:40px'><img id=c src=logo.svg style='position:absolute;top:0;left:0;height:24px;max-width:50%'></div>");
    StyledDocument styles(*doc, css::MediaContext{400, 300});
    FixedText measurer;
    const PageLayout r = layoutPage(*doc, styles, measurer, &images, 400, 300);
    const auto w = [&](const char* id) {
        for (const auto& b : r.boxes)
            if (const std::string* v = b.node->attr("id"); v && *v == id) return b.w;
        return -1.0f;
    };
    EXPECT_NEAR(w("a"), 24 * 3.36f, 0.5);
    EXPECT_NEAR(w("b"), 24 * 3.36f, 0.5);   // under its max-width (102)
    EXPECT_NEAR(w("c"), 50, 0.5);           // held to 50% of 100
}

// A checkbox or radio button with appearance: none draws no box, tick or dot of its own
// (fedoraproject.org's menu put radio buttons over each link: white circles over the links).
TEST(Forms, AppearanceNoneCheckboxDrawsNothingOfItsOwn) {
    const auto parts = [](const char* html) {
        const auto r = layout(html);
        int n = 0;
        for (const PaintOp& op : r.page.ops)
            if (op.box && (op.box->part == BoxPaint::Part::Radio || op.box->part == BoxPaint::Part::Checkbox)) ++n;
        return n;
    };
    EXPECT_EQ(parts("<input type=radio><input type=checkbox checked>"), 2);
    EXPECT_EQ(parts("<style>input{appearance:none}</style><input type=radio><input type=checkbox checked>"), 0);
    EXPECT_EQ(parts("<input type=radio style='-webkit-appearance:none;width:20px;height:20px;background:red'>"), 0);
    // Nor a white field behind it, unless CSS gives it one (fedoraproject.org's covered its links).
    const auto r = layout("<style>body{margin:0}input{appearance:none;width:40px;height:20px;margin:0}</style><input type=radio>");
    for (const PaintOp& op : r.page.ops)
        EXPECT_FALSE(op.kind == PaintKind::Rect && op.color.r == 255 && op.color.g == 255 && op.color.b == 255 && op.color.a > 0);
}

// An absolutely positioned box with no left or right of its own starts where it would
// have been in its line, and lines are aligned (apple.com centres its video by that and
// translate(-50%); it was half outside the window). The numbers are Chromium's.
TEST(Positioned, StaticPositionFollowsTextAlign) {
    const auto doc = parseHtml(
        "<style>body{margin:0;width:400px}div{position:relative;text-align:center;height:30px}"
        "i{position:absolute;width:20px;height:10px}b{display:inline-block;width:100px;height:10px}</style>"
        "<div><i id=a></i></div>"
        "<div><b></b><i id=b></i></div>"
        "<div><i id=c></i><b></b></div>"
        "<div style='text-align:right'><i id=d></i></div>"
        "<div style='text-align:right'><b></b><i id=e></i></div>"
        "<div><p>x</p><i id=f></i></div>"
        "<div><i id=g style='display:block'></i></div>"
        "<div><b></b><br><i id=h></i></div>"
        "<div><i id=k style='left:5px'></i></div>"
        "<div style='direction:rtl;text-align:start'><i id=o></i></div>");
    StyledDocument styles(*doc, css::MediaContext{400, 800});
    FixedText measurer;
    const PageLayout r = layoutPage(*doc, styles, measurer, nullptr, 400, 800);
    const auto x = [&](const char* id) {
        for (const auto& b : r.boxes)
            if (const std::string* v = b.node->attr("id"); v && *v == id) return b.x;
        return -1.0f;
    };
    const std::pair<const char*, float> want[] = {{"a", 200}, {"b", 250}, {"c", 150}, {"d", 400}, {"e", 400},
                                                  {"f", 200}, {"g", 0},   {"h", 200}, {"k", 5},   {"o", 380}};
    for (const auto& [id, at] : want) EXPECT_NEAR(x(id), at, 0.5) << id;
}

// A page changed at random, each layout told what has changed since the last (as a script's
// page is): the same as one made afresh, whatever was hidden, shown, moved or put back
// between, and changed meanwhile; and as many boxes kept as when it's told nothing.
TEST(Keep, ToldWhatChanged) {
    size_t kept_told = 0, kept_untold = 0, in_part = 0;
    for (unsigned seed = 1; seed <= 60; ++seed) {
        unsigned r = seed * 7919;
        const auto rnd = [&](unsigned n) {
            r = r * 1103515245u + 12345u;
            return (r >> 16) % n;
        };
        std::string html = "<!doctype html><style>.off{display:none} .big{font-size:20px} .flex{display:flex} .in b{color:red} .wide>div{padding:3px}"
                           " .c0{margin:4px} .c1::before{content:'+'} .c2{position:relative;left:3px} img{width:20px;height:10px}"
                           " .big+div{padding-left:7px} .in~div b{font-size:9px} .off+*{margin-top:2px}</style><body>";
        for (int i = 0; i < 6; ++i) {
            html += "<div class=c" + std::to_string(i % 3) + ">";
            for (int j = 0; j < 4; ++j) html += "<div>text " + std::to_string(j) + " <b>bold</b><span>span <i>it</i></span></div>";
            html += "<svg width=9 height=9><g><rect width=5 height=5 /></g></svg><select><option>a<option>bb</select><img src=wide.png></div>";
        }
        auto doc = parseHtml(html + "</body>");
        const auto set = [](Node* n, const char* name, const std::string& v) {
            for (Attribute& a : n->attrs)
                if (a.name == name) {
                    a.value = v;
                    return;
                }
            n->attrs.push_back({name, v});
        };
        std::vector<Node*> out;   // taken out of the page, to be put back
        const auto pick = [&](bool anywhere) {
            std::vector<Node*> all, todo{doc->body()};
            if (anywhere) todo.insert(todo.end(), out.begin(), out.end());
            while (!todo.empty()) {
                Node* n = todo.back();
                todo.pop_back();
                if (n->isElement()) all.push_back(n);
                todo.insert(todo.end(), n->children.begin(), n->children.end());
            }
            return all[rnd(static_cast<unsigned>(all.size()))];
        };
        const auto inPage = [&](const Node* n) {
            while (n->parent) n = n->parent;
            return n == doc->root();
        };
        LayoutState told, untold;
        FixedText text;
        TestImages images;
        const css::MediaContext media{400, 300};
        auto styles = std::make_unique<StyledDocument>(*doc, media, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, nullptr);
        PageLayout last = layoutPage(*doc, *styles, text, &images, 400, 300, nullptr, &told);
        (void)layoutPage(*doc, *styles, text, &images, 400, 300, nullptr, &untold);
        LayoutChanges since;
        since.clear();
        for (int step = 0; step < 25; ++step) {
            std::vector<const Node*> style_attributes, attributes;
            for (unsigned k = 1 + rnd(3); k > 0; --k) {
                Node* n = pick(true);
                const bool shown = inPage(n);
                switch (rnd(6)) {
                case 0:
                    set(n, "style", rnd(2) ? "margin-left:" + std::to_string(rnd(9)) + "px" : rnd(2) ? "display:none" : "");
                    if (shown) style_attributes.push_back(n);
                    break;
                case 1: {
                    static const char* const kClasses[] = {"off", "big", "flex", "in", "wide", "", "c1", "c2"};
                    set(n, "class", kClasses[rnd(8)]);
                    if (shown) attributes.push_back(n);
                    break;
                }
                case 2: {   // its text
                    if (n->children.empty() || n->children[0]->type != NodeType::Text) break;
                    n->children[0]->data = "now " + std::to_string(rnd(100));
                    if (shown) attributes.push_back(n);
                    break;
                }
                case 3:   // out
                    if (n == doc->body() || !n->parent) break;
                    if (shown) {
                        attributes.push_back(n->parent);
                        attributes.push_back(n);
                    }
                    n->parent->remove(n);
                    out.push_back(n);
                    break;
                case 4: {   // in again, anywhere
                    if (out.empty()) break;
                    Node* back = out.back();
                    out.pop_back();
                    Node* to = pick(false);
                    to->insertBefore(back, to->children.empty() || rnd(2) ? nullptr : to->children[0]);
                    attributes.push_back(to);
                    break;
                }
                default: {   // a new one
                    Node* made = doc->make(NodeType::Element);
                    made->name = rnd(2) ? "div" : "b";
                    Node* t = doc->make(NodeType::Text);
                    t->data = "new";
                    made->append(t);
                    n->append(made);
                    if (shown) attributes.push_back(n);
                }
                }
            }
            auto next = StyledDocument::withStyleAttributes(style_attributes, attributes, *doc, media, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, *styles);
            if (next && next->styledAnew()) {
                ++in_part;
                for (const auto* list : {&style_attributes, &attributes}) since.in.insert(since.in.end(), list->begin(), list->end());
                since.styled.insert(since.styled.end(), next->styledAnew()->begin(), next->styledAnew()->end());
            } else {
                since.all = true;
            }
            if (!next) next = std::make_unique<StyledDocument>(*doc, media, StyledDocument::SheetLoader{}, StyledDocument::ChMeasure{}, nullptr, styles.get());
            styles = std::move(next);
            if (rnd(4) == 0) continue;   // (styled again before it's laid out)
            told.changes = std::move(since);
            since = {};
            since.clear();
            PageLayout previous = std::move(last);
            last = layoutPage(*doc, *styles, text, &images, 400, 300, nullptr, &told, rnd(2) == 0, &previous);
            kept_told += told.kept;
            (void)layoutPage(*doc, *styles, text, &images, 400, 300, nullptr, &untold);
            kept_untold += untold.kept;
            const PageLayout fresh = layoutPage(*doc, *styles, text, &images, 400, 300);
            ASSERT_EQ(last.boxes.size(), fresh.boxes.size()) << seed << " step " << step;
            for (size_t i = 0; i < fresh.boxes.size(); ++i) {
                ASSERT_EQ(last.boxes[i].node, fresh.boxes[i].node) << seed << " step " << step;
                ASSERT_NEAR(last.boxes[i].x, fresh.boxes[i].x, 0.01) << seed << " step " << step << " box " << i;
                ASSERT_NEAR(last.boxes[i].y, fresh.boxes[i].y, 0.01) << seed << " step " << step << " box " << i;
                ASSERT_NEAR(last.boxes[i].w, fresh.boxes[i].w, 0.01) << seed << " step " << step << " box " << i;
                ASSERT_NEAR(last.boxes[i].h, fresh.boxes[i].h, 0.01) << seed << " step " << step << " box " << i;
            }
            if (last.places_only) continue;
            ASSERT_EQ(last.ops.size(), fresh.ops.size()) << seed << " step " << step;
            for (size_t i = 0; i < fresh.ops.size(); ++i) {
                ASSERT_EQ(last.ops[i].text, fresh.ops[i].text) << seed << " step " << step << " op " << i;
                ASSERT_NEAR(last.ops[i].x, fresh.ops[i].x, 0.01) << seed << " step " << step << " op " << i;
                ASSERT_NEAR(last.ops[i].y, fresh.ops[i].y, 0.01) << seed << " step " << step << " op " << i;
                ASSERT_TRUE(last.ops[i].color == fresh.ops[i].color) << seed << " step " << step << " op " << i;
            }
        }
    }
    EXPECT_GT(in_part, 1000u);
    EXPECT_EQ(kept_told, kept_untold);
}

// A <video> of a fixed size gets its first frame: nothing else of the page changed with it,
// and it was taken to be as it had been, empty (a page's camera was never seen).
TEST(Keep, AVideosFirstFrame) {
    struct : ImageSizes {
        bool here = false;
        std::optional<std::pair<float, float>> imageSize(const std::string& src) override {
            return here && videoOfSource(src) ? std::optional(std::pair(640.0f, 480.0f)) : std::nullopt;
        }
    } frames;
    auto doc = parseHtml("<!doctype html><body><p>above</p><video style='display:block;width:64px;height:48px'></video><p>below</p></body>");
    FixedText text;
    LayoutState state;
    StyledDocument s(*doc, css::MediaContext{400, 300});
    const auto pictures = [&](PageLayout* before) {
        state.changes.clear();                 // (nothing a script did)
        PageLayout page = layoutPage(*doc, s, text, &frames, 400, 300, nullptr, &state, false, before);
        const auto n = std::ranges::count(page.ops, PaintKind::Image, &PaintOp::kind);
        return std::pair(n, std::move(page));
    };
    auto [none, first] = pictures(nullptr);
    EXPECT_EQ(none, 0);
    frames.here = true;
    auto [one, second] = pictures(&first);
    EXPECT_EQ(one, 1);
}

// A tab goes to the next stop, not so many spaces on: columns made with them line up.
TEST(Inline, TabsGoToTheNextStop) {
    const auto r = layout("<style>pre{margin:0}</style><pre>a\t<b id=a>x</b>\nabc\t<b id=b>x</b>\n12345678\t<b id=c>x</b></pre>"
                          "<pre style='tab-size:4'>a\t<b id=d>x</b></pre><pre style='tab-size:30px'>a\t<b id=e>x</b></pre>"
                          "<pre id=p>        <b id=space>x</b></pre><pre><code style='tab-size:4'>a\t<b id=f>x</b></code></pre>");
    const float eight = r.box("space").x;
    EXPECT_GT(eight, 0);
    EXPECT_FLOAT_EQ(eight, r.box("a").x);
    EXPECT_FLOAT_EQ(eight, r.box("b").x);
    EXPECT_FLOAT_EQ(eight * 2, r.box("c").x);
    EXPECT_FLOAT_EQ(eight / 2, r.box("d").x);
    EXPECT_FLOAT_EQ(30, r.box("e").x);
    EXPECT_FLOAT_EQ(eight / 2, r.box("f").x);
}

// An underline has a colour, a thickness and a distance of its own: none is seen of a
// transparent one (links underlined only while they're pointed at).
TEST(Inline, UnderlinesHaveTheirOwnColour) {
    const auto lines = [](const char* css) {
        const auto r = layout(std::string("<div style='color:rgb(1,2,3);") + css + "'>x<b>y</b></div>");
        std::vector<PaintOp> out;
        for (const PaintOp& op : r.page.ops)
            if (op.kind == PaintKind::Rect) out.push_back(op);
        return out;
    };
    const auto plain = lines("text-decoration:underline");
    ASSERT_FALSE(plain.empty());
    EXPECT_EQ(1, int(plain[0].color.r));
    EXPECT_TRUE(lines("text-decoration:underline transparent").empty());
    EXPECT_TRUE(lines("text-decoration:underline;text-decoration-color:transparent").empty());
    const auto red = lines("text-decoration:underline rgb(200,0,0) 3px;text-underline-offset:4px");
    ASSERT_EQ(plain.size(), red.size());
    for (const PaintOp& op : red) {
        EXPECT_EQ(200, int(op.color.r));
        EXPECT_FLOAT_EQ(3, op.h);
        EXPECT_FLOAT_EQ(plain[0].y + 3, op.y);
    }
    EXPECT_EQ(1, int(lines("text-decoration-color:red;text-decoration:underline").at(0).color.r));   // (the shorthand sets it back)
}

TEST(Table, ACaptionBelow) {
    const auto r = layout("<table id=t><caption id=c style='caption-side:bottom'>below</caption><tr><td id=d>x</td></tr></table><p id=after>y</p>");
    EXPECT_GE(r.box("c").y, r.box("d").y + r.box("d").h);
    EXPECT_GE(r.box("after").y, r.box("c").y + r.box("c").h);
}

// list-style-position: inside: the marker's on the item's first line, before its text.
TEST(Lists, MarkersInside) {
    const auto r = layout("<style>ul,ol{padding:0;margin:0;list-style-position:inside}</style><ol><li id=n>a<li>b</ol><ul><li id=d><b id=t>c</b></ul>"
                          "<ul style='list-style:none inside'><li><b id=none>d</b></ul>");
    const std::vector<std::string> t = r.texts();
    EXPECT_NE(t.end(), std::ranges::find_if(t, [](const std::string& x) { return x.starts_with("1."); }));
    EXPECT_NE(t.end(), std::ranges::find_if(t, [](const std::string& x) { return x.starts_with("2."); }));
    for (const PaintOp& op : r.page.ops) EXPECT_GE(op.x, -1);   // (none of it to the left)
    const auto disc = std::ranges::find_if(r.page.ops, [](const PaintOp& op) { return op.kind == PaintKind::Rect && op.radius > 0 && op.w == op.h; });
    ASSERT_NE(disc, r.page.ops.end());
    EXPECT_GE(r.box("t").x, disc->x + disc->w);
    EXPECT_FLOAT_EQ(0, r.box("none").x);
}

// text-align: justify: full lines reach both edges, the last one doesn't, nor one before a <br>.
TEST(Inline, JustifiedLines) {
    // (5px a character here: "aa bb cc" is 40 of 50.)
    const auto r = layout("<div style='width:50px;text-align:justify'>aa bb <u>cc</u> dddd eeee ff<br>g h</div>");
    std::vector<const PaintOp*> text;
    for (const PaintOp& op : r.page.ops)
        if (op.kind == PaintKind::Text) text.push_back(&op);
    const auto at = [&](const std::string& start) {
        for (const PaintOp* op : text)
            if (op->text.starts_with(start)) return op->x;
        ADD_FAILURE() << "no " << start;
        return -1.0f;
    };
    EXPECT_FLOAT_EQ(0, at("aa"));
    EXPECT_FLOAT_EQ(20, at("bb"));
    EXPECT_FLOAT_EQ(40, at("cc"));     // (its end at 50)
    EXPECT_FLOAT_EQ(0, at("dddd"));
    EXPECT_FLOAT_EQ(30, at("eeee"));
    EXPECT_FLOAT_EQ(0, at("ff"));
    EXPECT_FLOAT_EQ(0, at("g h"));     // (whole: not shared out)
}

// The lines of a text: how each is drawn, and how it goes on from the one before.
static std::vector<std::pair<std::string, LineJoin>> linesOf(const char* html) {
    std::vector<std::pair<std::string, LineJoin>> out;
    float y = -1;
    const auto r = layout(html);
    for (const PaintOp& op : r.page.ops) {
        if (op.kind != PaintKind::Text) continue;
        if (out.empty() || op.y != y) out.emplace_back(op.text, op.join);
        else out.back().first += op.text;
        y = op.y;
    }
    return out;
}
using Lines = std::vector<std::pair<std::string, LineJoin>>;

TEST(Inline, LinesSayHowTheyGoOn) {
    // (5px a character, 10 a line.)
    EXPECT_EQ((Lines{{"aaaa bbbb", LineJoin::None}, {"cccc", LineJoin::Space}, {"dd", LineJoin::None}}), linesOf("<div style='width:50px'>aaaa bbbb cccc<br>dd</div>"));
    EXPECT_EQ((Lines{{"aaaaaaa-", LineJoin::None}, {"bbbbbbb", LineJoin::Inside}}), linesOf("<div style='width:50px'>aaaaaaa-bbbbbbb</div>"));
    EXPECT_EQ((Lines{{"aaaa", LineJoin::None}, {"bbbb", LineJoin::None}}), linesOf("<div style='width:50px'><p>aaaa</p><p>bbbb</p></div>"));
    EXPECT_EQ((Lines{{"aa bb", LineJoin::None}, {"cccccccc", LineJoin::Space}}), linesOf("<div style='width:50px;text-align:justify'>aa bb cccccccc</div>"));
}

// Soft hyphens and zero width spaces: not drawn, and a line may end there, with a hyphen or not.
TEST(Inline, SoftHyphens) {
    EXPECT_EQ((Lines{{"hyphenation", LineJoin::None}}), linesOf("<div style='width:100px'>hy&shy;phen&shy;ation</div>"));
    EXPECT_EQ((Lines{{"hyphen-", LineJoin::None}, {"ation", LineJoin::Hyphen}}), linesOf("<div style='width:50px'>hy&shy;phen&shy;ation</div>"));
    EXPECT_EQ((Lines{{"a hyphen-", LineJoin::None}, {"ation b", LineJoin::Hyphen}}), linesOf("<div style='width:50px'>a hy&shy;phen&shy;ation b</div>"));
    EXPECT_EQ((Lines{{"abcdefg", LineJoin::None}, {"hyphen-", LineJoin::Space}, {"ation", LineJoin::Hyphen}}), linesOf("<div style='width:50px'>abcdefg hy&shy;phen&shy;ation</div>"));
    EXPECT_EQ((Lines{{"hy-", LineJoin::None}, {"phen-", LineJoin::Hyphen}, {"ation", LineJoin::Hyphen}}), linesOf("<div style='width:5px'>hy&shy;phen&shy;ation</div>"));
    EXPECT_EQ((Lines{{"hyphenation", LineJoin::None}}), linesOf("<div style='width:5px;white-space:nowrap'>hy&shy;phen&shy;ation</div>"));
    EXPECT_EQ((Lines{{"ab", LineJoin::None}}), linesOf("<div style='width:50px'>&shy;a&shy;&shy;b&shy;</div>"));
    EXPECT_EQ((Lines{{"aaaaaa", LineJoin::None}, {"bbbbbb", LineJoin::Inside}}), linesOf("<div style='width:50px'>aaaaaa&#8203;bbbbbb</div>"));
    EXPECT_EQ((Lines{{"aaabbb", LineJoin::None}}), linesOf("<div style='width:50px'>aaa&#8203;bbb</div>"));
}

TEST(Inline, HyphensNone) {
    EXPECT_EQ((Lines{{"hyphenation", LineJoin::None}}), linesOf("<div style='width:30px;hyphens:none'>hy&shy;phen&shy;<b>a</b>tion</div>"));
    EXPECT_EQ((Lines{{"hy-", LineJoin::None}, {"phen", LineJoin::Hyphen}}), linesOf("<div style='width:25px;hyphens:none'><p style='hyphens:manual'>hy&shy;phen</div>"));
}

// A box that scrolls and says its bars aren't to be seen: scrollbar-width, or ::-webkit-scrollbar.
TEST(Scrolling, BarsNotToBeSeen) {
    // Which bars may be seen of the box: d(own), a(cross).
    const auto bars = [](const char* css) {
        const auto r = layout((std::string("<style>#s{width:50px;height:50px;overflow:auto}") + css + "</style><div id=s class=c><div style='width:200px;height:200px'></div></div>").c_str());
        std::string out;
        for (const Pin& p : r.page.pins)
            if (p.scroller) out += std::string(p.down && p.bar_down ? "d" : "") + (p.across && p.bar_across ? "a" : "") + ".";
        return out;
    };
    EXPECT_EQ("da.", bars(""));
    EXPECT_EQ(".", bars("#s{scrollbar-width:none}"));
    EXPECT_EQ("da.", bars("#s{scrollbar-width:thin}"));
    EXPECT_EQ(".", bars("#s::-webkit-scrollbar{display:none}"));
    EXPECT_EQ(".", bars("::-webkit-scrollbar{display:none}"));
    EXPECT_EQ("a.", bars(".c::-webkit-scrollbar{width:0}"));
    EXPECT_EQ("d.", bars(".c::-webkit-scrollbar{height:0px}"));
    EXPECT_EQ("da.", bars("#s::-webkit-scrollbar{width:8px;height:8px;background:red}"));
    EXPECT_EQ("da.", bars("::-webkit-scrollbar{display:none} #s::-webkit-scrollbar{display:block}"));
    EXPECT_EQ("da.", bars("#t::-webkit-scrollbar{display:none} #s::-webkit-scrollbar-thumb{display:none}"));
    EXPECT_EQ(".", bars("#s{visibility:hidden}"));
    EXPECT_EQ(".", bars("body{opacity:0}"));
    EXPECT_EQ("da.", bars("body{opacity:.5}"));
    EXPECT_EQ("da.", bars("@media (max-width:1px){#s::-webkit-scrollbar{display:none}}"));
}

// What's kept of spaces and breaks, and whether lines wrap, apart as well as together.
TEST(Inline, WhiteSpaceInParts) {
    const auto lines = [](const char* css) {
        std::string out;
        for (const auto& l : linesOf((std::string("<div style='width:20px;") + css + "'>aa  bb\ncc</div>").c_str())) out += l.first + "|";
        return out;
    };
    EXPECT_EQ("aa|bb|cc|", lines(""));
    const std::string pre = lines("white-space:pre"), pre_wrap = lines("white-space:pre-wrap"), nowrap = lines("white-space:nowrap"), pre_line = lines("white-space:pre-line");
    EXPECT_NE(pre, pre_wrap);
    EXPECT_NE(pre, nowrap);
    EXPECT_EQ(nowrap, lines("text-wrap:nowrap"));
    EXPECT_EQ(nowrap, lines("text-wrap-mode:nowrap"));
    EXPECT_EQ(nowrap, lines("white-space:collapse nowrap"));
    EXPECT_EQ(pre, lines("white-space:pre-wrap;text-wrap:nowrap"));
    EXPECT_EQ(pre, lines("white-space-collapse:preserve;text-wrap-mode:nowrap"));
    EXPECT_EQ(pre, lines("white-space:preserve nowrap"));
    EXPECT_EQ(pre_wrap, lines("white-space-collapse:preserve"));
    EXPECT_EQ(pre_wrap, lines("white-space:pre;text-wrap:wrap"));
    EXPECT_EQ(pre_line, lines("white-space-collapse:preserve-breaks"));
    EXPECT_EQ(nowrap, lines("white-space:nowrap;white-space:nonsense"));
    EXPECT_EQ("aa|bb|cc|", lines("white-space:nowrap;text-wrap:balance"));
}

// text-transform in every alphabet with two cases, and where words begin.
TEST(Inline, CaseInEveryAlphabet) {
    const auto text = [](const char* how, const char* s) {
        const Lines l = linesOf((std::string("<div style='text-transform:") + how + "'>" + s + "</div>").c_str());
        return l.empty() ? std::string() : l[0].first;
    };
    EXPECT_EQ("ÉCOLE ПРИВЕТ ΑΒΓ STRASSE", text("uppercase", "école привет αβγ straße"));
    EXPECT_EQ("école привет", text("lowercase", "ÉCOLE ПРИВЕТ"));
    EXPECT_EQ("École Привет Ab", text("capitalize", "école привет ab"));
    EXPECT_EQ("Don't (See) Well-Known 3rd E.g. \u201cSo\u201d", text("capitalize", "don't (see) well-known 3rd e.g. \u201cso\u201d"));
    EXPECT_EQ("한국어 ABC", text("uppercase", "한국어 abc"));
}

// word-spacing: so much more at each space, inherited, and counted as a line fills.
TEST(Inline, WordSpacing) {
    const auto xs = [](const char* html) {
        std::vector<float> out;
        const auto r = layout(html);
        for (const PaintOp& op : r.page.ops)
            if (op.kind == PaintKind::Text && op.text != " ") out.push_back(op.x);
        return out;
    };
    using X = std::vector<float>;
    EXPECT_EQ((X{0, 20, 40}), xs("<div style='word-spacing:10px'>a b  c</div>"));
    EXPECT_EQ((X{0, 20, 0}), xs("<div style='width:30px;word-spacing:10px'>a b c</div>"));
    EXPECT_EQ((X{0, 20}), xs("<pre style='word-spacing:10px'>a b</pre>"));
    EXPECT_EQ((X{0, 7}), xs("<div style='word-spacing:-3px'>a b</div>"));
}

// overflow-wrap: a word too long for a line of its own is broken anywhere, if it says so.
TEST(Inline, WordsTooLongForALine) {
    const Lines whole{{"aa", LineJoin::None}, {"bbbbbbbbbbbbbb", LineJoin::Space}, {"c", LineJoin::Space}};
    EXPECT_EQ(whole, linesOf("<div style='width:30px'>aa bbbbbbbbbbbbbb c</div>"));
    const Lines broken{{"aa", LineJoin::None}, {"bbbbbb", LineJoin::Space}, {"bbbbbb", LineJoin::Inside}, {"bb c", LineJoin::Inside}};
    for (const char* style : {"overflow-wrap:break-word", "word-wrap:break-word", "overflow-wrap:anywhere", "word-break:break-word"})
        EXPECT_EQ(broken, linesOf((std::string("<div style='width:30px;") + style + "'>aa bbbbbbbbbbbbbb c</div>").c_str())) << style;
    EXPECT_EQ((Lines{{"aaaaaaaaaa", LineJoin::None}}), linesOf("<div style='width:30px;overflow-wrap:anywhere;white-space:nowrap'>aaaaaaaaaa</div>"));
    EXPECT_EQ((Lines{{"aaaaaa", LineJoin::None}, {"aabbbb", LineJoin::Inside}, {"b", LineJoin::Inside}}), linesOf("<div style='width:30px;overflow-wrap:anywhere'>aaaaaaaa<b>bbbbb</b></div>"));
    EXPECT_EQ((Lines{{"a", LineJoin::None}, {"b", LineJoin::Inside}}), linesOf("<div style='width:1px;overflow-wrap:anywhere'>ab</div>"));
    // How narrow its box may be: a letter with anywhere, the word with break-word.
    const auto r = layout("<div id=a style='width:min-content;overflow-wrap:anywhere'>aaaaaa</div><div id=b style='width:min-content;overflow-wrap:break-word'>aaaaaa</div>"
                          "<div style='display:flex;width:30px'><div id=c style='overflow-wrap:break-word;min-width:0'>aaaaaaaaaaaa</div></div>");
    EXPECT_FLOAT_EQ(5, r.box("a").w);
    EXPECT_FLOAT_EQ(30, r.box("b").w);
    EXPECT_FLOAT_EQ(30, r.box("c").w);
}

// quotes: a <q> in a <q> has the inner marks; a page may give its own, or none.
TEST(Inline, QuoteMarks) {
    const auto text = [](const char* html) {
        std::string out;
        for (const auto& [line, join] : linesOf(html)) out += line;
        return out;
    };
    EXPECT_EQ("“a ‘b’ c”", text("<q>a <q>b</q> c</q>"));
    EXPECT_EQ("«a <b <c> > d»", text("<div style=\"quotes:'«' '»' '<' '>'\"><q>a <q>b <q>c</q> </q> d</q></div>"));
    EXPECT_EQ("a", text("<q style='quotes:none'>a</q>"));
    EXPECT_EQ("“a ‘b", text("<style>i::before{content:open-quote}</style><q style='content:none'>a <i>b</i></q>").substr(0, std::string("“a ‘b").size()));
}

TEST(Paint, PixelatedPictures) {
    const auto r = layout("<div style='image-rendering:pixelated'><canvas></canvas><canvas style='image-rendering:auto'></canvas></div>");
    std::vector<bool> got;
    for (const PaintOp& op : r.page.ops)
        if (op.kind == PaintKind::Image) got.push_back(op.pixelated);
    EXPECT_EQ((std::vector<bool>{true, false}), got);
    const Raster two{.width = 2, .height = 1, .rgba = {1, 1, 1, 255, 9, 9, 9, 255}}, big = enlargedSquares(two, 6, 2);
    ASSERT_EQ(48u, big.rgba.size());
    for (size_t i = 0; i < 12; ++i) EXPECT_EQ(i % 6 < 3 ? 1 : 9, big.rgba[i * 4]) << i;
}

// text-align-last: where a block's last line goes, and one before a <br>.
TEST(Inline, TheLastLinesOwnAlignment) {
    const auto xs = [](const std::string& style) {
        std::vector<float> out;
        const auto r = layout(("<div style='width:50px;" + style + "'>aaaa bbbb cc<br>d e</div>").c_str());
        for (const PaintOp& op : r.page.ops)
            if (op.kind == PaintKind::Text && op.text != " ") out.push_back(op.x);
        return out;
    };
    using X = std::vector<float>;
    EXPECT_EQ((X{0, 0, 0}), xs(""));
    EXPECT_EQ((X{0, 20, 17.5f}), xs("text-align-last:center"));
    EXPECT_EQ((X{0, 40, 35}), xs("text-align-last:end"));
    EXPECT_EQ((X{2.5f, 0, 0}), xs("text-align:center;text-align-last:left"));
    EXPECT_EQ((X{0, 0, 0, 45}), xs("text-align-last:justify"));
    EXPECT_EQ((X{0, 30, 20, 17.5f}), xs("text-align:justify;text-align-last:center").size() == 4 ? xs("text-align:justify;text-align-last:center") : X{});
}

// empty-cells: hide: no box is drawn for a cell with nothing in it, but with collapsed borders.
TEST(Tables, EmptyCellsHidden) {
    const auto reds = [](const std::string& style) {
        int n = 0;
        const auto r = layout(("<style>td{background:red}</style><table style='" + style + "'><tr><td>a<td><td> <td><i></i>b<td><img width=5 height=5></table>").c_str());
        for (const PaintOp& op : r.page.ops) n += op.kind == PaintKind::Rect && op.color.r == 255 && op.color.g == 0;
        return n;
    };
    EXPECT_EQ(5, reds(""));
    EXPECT_EQ(3, reds("empty-cells:hide"));
    EXPECT_EQ(5, reds("empty-cells:hide;border-collapse:collapse"));
}

TEST(Forms, AccentColour) {
    const auto r = layout("<div style='accent-color:rgb(1,2,3)'><input type=checkbox checked><input type=radio style='accent-color:auto'><input type=range></div>");
    std::vector<Color> got;
    for (const PaintOp& op : r.page.ops)
        if (op.box && (op.box->part == BoxPaint::Part::Radio || op.box->part == BoxPaint::Part::Checkbox || op.box->part == BoxPaint::Part::Slider)) got.push_back(op.box->accent);
    EXPECT_EQ((std::vector<Color>{{1, 2, 3, 255}, {0x00, 0x75, 0xff, 255}, {1, 2, 3, 255}}), got);
}

// user-select: none: its text says so, and what's in it, but for what says text.
TEST(Inline, UnselectableText) {
    const auto r = layout("<p><span style='user-select:none'>one <b>two</b> <i style='user-select:text'>three</i></span> four</p>"
                          "<p style='-webkit-user-select:none'>five</p>");
    int seen = 0;
    for (const PaintOp& op : r.page.ops) {
        if (op.kind != PaintKind::Text) continue;
        for (const auto& [word, off] : {std::pair{"one", true}, {"two", true}, {"three", false}, {"four", false}, {"five", true}})
            if (op.text.find(word) != std::string::npos) {
                EXPECT_EQ(off, op.unselectable) << word;
                ++seen;
            }
    }
    EXPECT_EQ(5, seen);
}

// list-style-image: the picture where the symbol was, or inside as a picture of the line's;
// one that isn't here leaves the symbol; the shorthand without a type is a disc's again.
TEST(Lists, PicturesForSymbols) {
    const auto r = layout("<style>body{margin:0}ul{margin:0;padding:0 0 0 40px}</style>"
                          "<ul style='list-style-image:url(tile.png)'><li>a</li></ul>"
                          "<ul style='list-style:none inside url(tile.png)'><li><b>b</b></li></ul>"
                          "<ul style='list-style:url(gone.png)'><li>c</li></ul>"
                          "<ul style='list-style:none'><li style='list-style:outside'>d</li></ul>");
    std::vector<const PaintOp*> pictures, dots;
    float b = -1;
    for (const PaintOp& op : r.page.ops) {
        if (op.kind == PaintKind::Image) pictures.push_back(&op);
        if (op.kind == PaintKind::Rect && op.radius > 0) dots.push_back(&op);
        if (op.kind == PaintKind::Text && op.text == "b") b = op.x;
    }
    ASSERT_EQ(2u, pictures.size());
    EXPECT_FLOAT_EQ(40 - 10 - 7, pictures[0]->x);
    EXPECT_FLOAT_EQ(40, pictures[1]->x);
    EXPECT_FLOAT_EQ(40 + 10 + 7, b);
    EXPECT_EQ(2u, dots.size());
    EXPECT_NE(std::ranges::find(r.page.images_wanted, "gone.png"), r.page.images_wanted.end());
}
