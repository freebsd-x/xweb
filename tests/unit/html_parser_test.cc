// What the html5lib suite doesn't check: our limits and the serializer.

#include <gtest/gtest.h>

#include <new>
#include <string>

#include "xweb/html_parser.h"

using namespace fbx::xweb;

TEST(HtmlParser, ParsesADocument) {
    const auto doc = parseHtml("<!doctype html><title>Hi</title><p class=a>one<p>two");
    ASSERT_NE(doc->body(), nullptr);
    EXPECT_FALSE(doc->quirks);
    EXPECT_EQ(doc->head()->children[0]->textContent(), "Hi");
    ASSERT_EQ(doc->body()->children.size(), 2u);
    EXPECT_EQ(*doc->body()->children[0]->attr("class"), "a");
    EXPECT_EQ(doc->body()->children[1]->textContent(), "two");
}

TEST(HtmlParser, NoDoctypeMeansQuirks) { EXPECT_TRUE(parseHtml("<p>x")->quirks); }

TEST(HtmlParser, TransitionalDoctypesAreLimitedQuirks) {
    const auto xhtml = parseHtml("<!DOCTYPE html PUBLIC \"-//W3C//DTD XHTML 1.0 Transitional//EN\" \"http://www.w3.org/TR/xhtml1/DTD/xhtml1-transitional.dtd\"><p>x");
    EXPECT_FALSE(xhtml->quirks);
    EXPECT_TRUE(xhtml->limited_quirks);
    const auto html4 = parseHtml("<!DOCTYPE HTML PUBLIC \"-//W3C//DTD HTML 4.01 Transitional//EN\" \"http://www.w3.org/TR/html4/loose.dtd\"><p>x");
    EXPECT_FALSE(html4->quirks);
    EXPECT_TRUE(html4->limited_quirks);
    EXPECT_TRUE(parseHtml("<!DOCTYPE HTML PUBLIC \"-//W3C//DTD HTML 4.01 Transitional//EN\"><p>x")->quirks);
    EXPECT_FALSE(parseHtml("<!doctype html><p>x")->limited_quirks);
}

TEST(HtmlParser, SerializesAsABrowserWould) {
    EXPECT_EQ(serializeDocument(*parseHtml("<!doctype html><a href='x&amp;y\"z'>a &lt; b\xC2\xA0</a><br><style>a>b{}</style>")),
              "<!DOCTYPE html><html><head></head><body><a href=\"x&amp;y&quot;z\">a &lt; b&nbsp;</a><br><style>a>b{}</style></body></html>");
}

TEST(HtmlParser, NestingStopsAtTheLimit) {
    std::string html;
    for (int i = 0; i < 200000; ++i) html += "<div>";
    const auto doc = parseHtml(html);
    size_t depth = 0;
    for (const Node* n = doc->body(); n && !n->children.empty(); n = n->children.back()) ++depth;
    EXPECT_LE(depth, kMaxOpenElements + 8);
}

TEST(HtmlParser, InvalidUtf8BecomesReplacementCharacters) {
    const auto doc = parseHtml("<p>a\xFF\xC0\x80z");
    EXPECT_EQ(doc->body()->textContent(), "a\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBDz");
}

TEST(HtmlParser, EndOfInputInsideATagDropsIt) {
    const auto doc = parseHtml("<p>x<div class=");
    EXPECT_EQ(serializeChildren(*doc->body()), "<p>x</p>");
}

TEST(HtmlParser, SummaryClicksToggleTheirDetails) {
    auto doc = parseHtml("<details id=d><summary id=s><b id=b>x</b><a id=a href=#>l</a></summary><summary id=t>2</summary><p id=p>y</p></details>");
    const auto find = [&](const char* id) {
        std::vector<Node*> stack{doc->root()};
        while (!stack.empty()) {
            Node* n = stack.back();
            stack.pop_back();
            if (const std::string* v = n->attr("id"); v && *v == id) return n;
            for (Node* c : n->children) stack.push_back(c);
        }
        return static_cast<Node*>(nullptr);
    };
    EXPECT_EQ(detailsToggledBy(find("b")), find("d"));
    EXPECT_EQ(detailsToggledBy(find("s")), find("d"));
    EXPECT_EQ(detailsToggledBy(find("a")), nullptr);   // the link takes it
    EXPECT_EQ(detailsToggledBy(find("t")), nullptr);   // not the first summary
    EXPECT_EQ(detailsToggledBy(find("p")), nullptr);
}

// What a block given back reads as: were a string or a list of all zeroes no longer an empty
// one, NodeStore couldn't do as it does.
TEST(Dom, ANodeOfZeroesIsAnEmptyComment) {
    alignas(Node) unsigned char bytes[sizeof(Node)] = {};
    const Node& n = *std::launder(reinterpret_cast<const Node*>(bytes));
    EXPECT_EQ(NodeType::Comment, n.type);
    EXPECT_TRUE(n.name.empty() && n.data.empty() && n.name == "" && std::string(n.data.c_str()).empty());
    EXPECT_TRUE(n.attrs.empty() && n.children.empty() && n.attrs.begin() == n.attrs.end() && !n.attr("id"));
    EXPECT_TRUE(!n.parent && !n.template_content && !n.shadow_root && !n.shadow_host && !n.template_host && !n.xml() && !n.motions());
    EXPECT_EQ(0u, n.state());
    EXPECT_TRUE(n.rare().adopted_css.empty() && n.textContent().empty());
}

// A page's nodes in blocks: one whose nodes have all been let go of is given back, and reads as
// empty comments; one with a node still wanted stays, that node as it was.
TEST(Dom, BlocksOfNodesLetGoAreGivenBack) {
    Document d;
    std::vector<Node*> nodes;
    for (int i = 0; i < 5000; ++i) {
        Node* n = nodes.emplace_back(d.make(NodeType::Element));
        n->name = "a-name-that-is-longer-than-fits-in-a-string-itself";
        n->attrs.push_back({"class", "a value that's longer than fits in a string itself"});
        n->makeRare().public_id = "x";
        if (i) nodes[static_cast<size_t>(i) - 1]->children.push_back(n), n->parent = nodes[static_cast<size_t>(i) - 1];
    }
    const size_t held = d.nodes().blocksHeld();
    EXPECT_GT(held, 40u);
    Node* const kept = nodes[3000];
    for (Node* n : nodes)
        if (n != kept) d.letGo(n), d.letGo(n);
    EXPECT_EQ(2u, d.nodes().blocksHeld());   // (the kept one's, and the last, not full yet)
    for (const Node* n : nodes)
        if (n != kept) ASSERT_TRUE(n->name.empty() && n->attrs.empty() && n->children.empty() && !n->parent && n->rare().public_id.empty() && !n->attr("class"));
    EXPECT_FALSE(nodes[1500]->isElement());   // (in one given back)
    EXPECT_EQ("a value that's longer than fits in a string itself", *kept->attr("class"));
    kept->children.clear();
    for (Node* n : nodes) d.letGo(n);
    EXPECT_EQ(1u, d.nodes().blocksHeld());
    EXPECT_EQ("new", (nodes[0] = d.make(NodeType::Text), nodes[0]->data = "new"));
}
