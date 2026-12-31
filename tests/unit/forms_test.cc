// Form state and submission: what a form sends, against the HTML standard.

#include <gtest/gtest.h>

#include <string>

#include "xweb/forms.h"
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

}  // namespace

TEST(Forms, ASliderGoesByItsSteps) {
    const auto doc = parseHtml(R"H(<input type=range id=a><input type=range id=b min=-1 max=1 step=0.25><input type=range id=c max=0><input type=range id=d step=any max=1>)H");
    const Node *a = byId(*doc, "a"), *b = byId(*doc, "b"), *c = byId(*doc, "c"), *d = byId(*doc, "d");
    EXPECT_EQ(controlKind(a), ControlKind::Range);
    EXPECT_EQ(sliderValue(a, 0.304f), "30");
    EXPECT_EQ(sliderValue(a, -3), "0");
    EXPECT_EQ(sliderValue(a, 3), "100");
    EXPECT_FLOAT_EQ(sliderAt(a, "25"), 0.25f);
    EXPECT_EQ(sliderMoved(a, "50", 1), "51");
    EXPECT_EQ(sliderMoved(a, "100", 1), "100");
    EXPECT_EQ(sliderPage(a), 10);
    EXPECT_EQ(sliderValue(b, 0.6f), "0.25");
    EXPECT_EQ(sliderMoved(b, "0.25", -2), "-0.25");
    EXPECT_FLOAT_EQ(sliderAt(b, "0"), 0.5f);
    EXPECT_EQ(sliderPage(b), 1);
    EXPECT_FLOAT_EQ(sliderAt(c, "0"), 0.0f);
    EXPECT_EQ(sliderValue(c, 0.5f), "0");
    EXPECT_EQ(sliderMoved(d, "0.5", 1), "0.51");
}

TEST(Forms, UrlEncoding) {
    EXPECT_EQ(urlEncodeForm({{"q", "a b&c=d"}, {"x", "*-._~"}}), "q=a+b%26c%3Dd&x=*-._%7E");
    EXPECT_EQ(urlEncodeForm({{"k", "한"}}), "k=%ED%95%9C");
}

TEST(Forms, GetSubmissionCollectsWhatIsOn) {
    const auto doc = parseHtml(R"H(<form id=f action="/search?old=1#top">
        <input name=q value="hello world">
        <input name=off disabled value=x>
        <input type=checkbox name=a checked><input type=checkbox name=b value=yes>
        <input type=radio name=r value=1><input type=radio name=r value=2 checked>
        <select name=s><option>One<option value=2 selected>Two</select>
        <textarea name=t>line1
line2</textarea>
        <input type=submit name=go value=Go id=go><input type=submit name=other value=No>
        <input type=hidden name=_charset_>
        <input name="">
        <fieldset disabled><input name=fs value=1></fieldset>
        </form>)H");
    FormState st;
    const auto sub = submitForm(byId(*doc, "f"), byId(*doc, "go"), st, "https://example.org/page");
    ASSERT_TRUE(sub);
    EXPECT_FALSE(sub->post);
    EXPECT_EQ(sub->url, "https://example.org/search?q=hello+world&a=on&r=2&s=2&t=line1%0D%0Aline2&go=Go&_charset_=UTF-8#top");
}

TEST(Forms, StateChangesWhatIsSent) {
    const auto doc = parseHtml(R"H(<form id=f action=/x><input id=q name=q value=a><input type=checkbox id=c name=c>
        <input type=radio id=r1 name=r value=1 checked><input type=radio id=r2 name=r value=2>
        <select id=s name=s><option>a<option>b<option>c</select></form>
        <form id=g><input type=radio id=r3 name=r value=3 checked></form>)H");
    FormState st;
    st.setValue(byId(*doc, "q"), "typed\nno newline");
    st.activate(byId(*doc, "c"));
    st.activate(byId(*doc, "r2"));
    st.select(byId(*doc, "s"), 2);
    EXPECT_FALSE(st.checked(byId(*doc, "r1")));
    EXPECT_TRUE(st.checked(byId(*doc, "r3")));   // another form's group
    auto sub = submitForm(byId(*doc, "f"), nullptr, st, "http://h/");
    ASSERT_TRUE(sub);
    EXPECT_EQ(sub->url, "http://h/x?q=typedno+newline&c=on&r=2&s=c");
    st.reset(byId(*doc, "f"));
    sub = submitForm(byId(*doc, "f"), nullptr, st, "http://h/");
    EXPECT_EQ(sub->url, "http://h/x?q=a&r=1&s=a");
}

TEST(Forms, FilesAreSentWithTheForm) {
    const auto doc = parseHtml(R"H(<form id=m method=post enctype=multipart/form-data action=up><input name=a value=v><input type=file name=pic id=pic><input type=file name=no>
        <input type=file value=evil></form><form id=g action=/s><input type=file name=pic id=g1></form>)H");
    FormState st;
    const std::string bytes("\x89\0\r\n\xff", 5);
    st.setFiles(byId(*doc, "pic"), {{"a \"b\".png", "image/png", 0, std::make_shared<const std::string>(bytes)}, {"c.bin", "", 0, nullptr}});
    auto sub = submitForm(byId(*doc, "m"), nullptr, st, "http://h/");
    ASSERT_TRUE(sub);
    const std::string mark = "--" + sub->content_type.substr(sub->content_type.find("boundary=") + 9);
    EXPECT_EQ(sub->body, mark + "\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nv\r\n" +
                         mark + "\r\nContent-Disposition: form-data; name=\"pic\"; filename=\"a %22b%22.png\"\r\nContent-Type: image/png\r\n\r\n" + bytes + "\r\n" +
                         mark + "\r\nContent-Disposition: form-data; name=\"pic\"; filename=\"c.bin\"\r\nContent-Type: application/octet-stream\r\n\r\n\r\n" +
                         mark + "\r\nContent-Disposition: form-data; name=\"no\"; filename=\"\"\r\nContent-Type: application/octet-stream\r\n\r\n\r\n" + mark + "--\r\n");
    st.setFiles(byId(*doc, "g1"), {{"n.txt", "", 0, nullptr}});
    sub = submitForm(byId(*doc, "g"), nullptr, st, "http://h/");
    EXPECT_EQ(sub->url, "http://h/s?pic=n.txt");              // (by its name only, as a browser does)
    const uint64_t was = st.filesVersion(byId(*doc, "pic"));
    st.reset(byId(*doc, "m"));
    EXPECT_TRUE(st.files(byId(*doc, "pic")).empty());
    EXPECT_NE(st.filesVersion(byId(*doc, "pic")), was);
    EXPECT_EQ(st.value(byId(*doc, "pic")), "");
}

TEST(Forms, PostEncodings) {
    const auto doc = parseHtml(R"H(<form id=f method=post action=submit><input name=a value="1 2"><input name='b"c' value=x></form>
        <form id=m method=POST enctype=multipart/form-data action=up><input name=a value=v></form>
        <form id=t method=post enctype=text/plain><input name=a value=v></form>
        <form id=d method=dialog><input name=a></form>
        <form id=j action="javascript:alert(1)"><input name=a></form>)H");
    FormState st;
    auto sub = submitForm(byId(*doc, "f"), nullptr, st, "https://h/dir/page");
    ASSERT_TRUE(sub);
    EXPECT_TRUE(sub->post);
    EXPECT_EQ(sub->url, "https://h/dir/submit");
    EXPECT_EQ(sub->content_type, "application/x-www-form-urlencoded");
    EXPECT_EQ(sub->body, "a=1+2&b%22c=x");
    sub = submitForm(byId(*doc, "m"), nullptr, st, "https://h/");
    ASSERT_TRUE(sub);
    ASSERT_TRUE(sub->content_type.starts_with("multipart/form-data; boundary="));
    const std::string boundary = sub->content_type.substr(sub->content_type.find('=') + 1);
    EXPECT_EQ(sub->body, "--" + boundary + "\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nv\r\n--" + boundary + "--\r\n");
    sub = submitForm(byId(*doc, "t"), nullptr, st, "https://h/p");
    ASSERT_TRUE(sub);
    EXPECT_EQ(sub->body, "a=v\r\n");
    EXPECT_FALSE(submitForm(byId(*doc, "d"), nullptr, st, "https://h/"));
    EXPECT_FALSE(submitForm(byId(*doc, "j"), nullptr, st, "https://h/"));
}

TEST(Forms, SubmitterOverridesAndOwners) {
    const auto doc = parseHtml(R"H(<form id=f action=/a><button id=b formaction=/b formmethod=post name=x value=1>B</button></form>
        <input id=out form=f name=o value=outside>)H");
    FormState st;
    const auto sub = submitForm(byId(*doc, "f"), byId(*doc, "b"), st, "http://h/");
    ASSERT_TRUE(sub);
    EXPECT_TRUE(sub->post);
    EXPECT_EQ(sub->url, "http://h/b");
    EXPECT_EQ(sub->body, "x=1&o=outside");
    EXPECT_EQ(formOwner(byId(*doc, "out")), byId(*doc, "f"));
    EXPECT_EQ(defaultButton(byId(*doc, "f")), byId(*doc, "b"));
}

TEST(Forms, ControlsAndLabels) {
    const auto doc = parseHtml(R"H(<label id=l1>Name <input id=i1></label><label id=l2 for=i2>Mail</label><input id=i2 type=email>
        <select id=s><optgroup><option disabled>a<option>b</optgroup></select><input id=m maxlength=3>)H");
    EXPECT_EQ(labelledControl(byId(*doc, "l1")), byId(*doc, "i1"));
    EXPECT_EQ(labelledControl(byId(*doc, "l2")), byId(*doc, "i2"));
    EXPECT_EQ(controlKind(byId(*doc, "i2")), ControlKind::Text);
    FormState st;
    EXPECT_EQ(st.selected(byId(*doc, "s")), 1);   // the first that isn't disabled
    st.setValue(byId(*doc, "m"), "한글입니다");
    EXPECT_EQ(st.value(byId(*doc, "m")), "한글입니다");   // (a script's: maxlength is for what's typed)
    const auto typed = [&](const std::string& was, std::string now, size_t caret) {
        keepToLimit(byId(*doc, "m"), was, now, caret);
        return now + "@" + std::to_string(caret);
    };
    EXPECT_EQ(typed("", "한글입니다", 15), "한글입@9");
    EXPECT_EQ(typed("abc", "aXbc", 2), "abc@1");         // full: what's typed isn't taken, and the end stays
    EXPECT_EQ(typed("ac", "aXYZc", 4), "aXc@2");         // pasted: as much as fits
    EXPECT_EQ(typed("aab", "aaab", 1), "aab@0");         // (the same letter again)
    EXPECT_EQ(typed("a👍", "axyz", 4), "axy@3");
    EXPECT_EQ(typed("a", "a👍👍", 9), "a👍@5");          // (an emoji is two)
    EXPECT_EQ(typed("abcdef", "abcde", 5), "abcde@5");   // more than fits already: can be made less
    EXPECT_EQ(typed("abcdef", "abcXdef", 4), "abcdef@3");
}

TEST(Forms, ImplicitSubmission) {
    const auto doc = parseHtml(R"H(<form id=one><input name=a></form><form id=two><input name=a><input name=b></form>)H");
    EXPECT_TRUE(implicitSubmissionAllowed(byId(*doc, "one")));
    EXPECT_FALSE(implicitSubmissionAllowed(byId(*doc, "two")));
}

TEST(Forms, HostileForms) {
    // Many controls, enormous values, groups and forms that point at each other.
    std::string html = "<form id=f action=/x>";
    for (int i = 0; i < 20000; ++i) html += "<input type=radio name=r value=" + std::to_string(i) + ">";
    html += "<select name=s>";
    for (int i = 0; i < 20000; ++i) html += "<option>o";
    html += "</select></form><input form=f name=far value=1><form id=g action='http://[::1'><input name=a></form>";
    const auto doc = parseHtml(html);
    FormState st;
    std::vector<const Node*> radios;
    std::vector<const Node*> todo{doc->root()};
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (controlKind(n) == ControlKind::Radio && radios.size() < 3) radios.push_back(n);
        todo.insert(todo.end(), n->children.begin(), n->children.end());
    }
    ASSERT_EQ(radios.size(), 3u);
    st.activate(radios[0]);
    st.activate(radios[1]);
    EXPECT_FALSE(st.checked(radios[0]));
    st.setValue(radios[2], std::string(8 << 20, 'x'));
    EXPECT_LE(st.value(radios[2]).size(), kMaxFieldBytes);
    const auto sub = submitForm(byId(*doc, "f"), nullptr, st, "http://h/");
    ASSERT_TRUE(sub);
    EXPECT_LT(sub->url.size(), 64u << 20);
    (void)submitForm(byId(*doc, "g"), nullptr, st, "http://h/");
    (void)submitForm(nullptr, nullptr, st, "");
}

TEST(Forms, AnEucKrPageSubmitsInEucKr) {
    // yes24's search: the page is EUC-KR, so is its query. What EUC-KR lacks goes as &#n;.
    auto doc = parseHtml("<form id=f action=/s><input name=q value='\xED\x95\x9C\xEA\xB8\x80 \xF0\x9F\x98\x80'>"
                         "<input type=hidden name=_charset_></form>"
                         "<form id=g action=/s accept-charset=utf-8><input name=q value='\xED\x95\x9C'></form>");
    FormState st;
    auto sub = submitForm(byId(*doc, "f"), nullptr, st, "http://h/", "ks_c_5601-1987");
    ASSERT_TRUE(sub);
    EXPECT_EQ(sub->url, "http://h/s?q=%C7%D1%B1%DB+%26%23128512%3B&_charset_=EUC-KR");
    sub = submitForm(byId(*doc, "g"), nullptr, st, "http://h/", "euc-kr");
    ASSERT_TRUE(sub);
    EXPECT_EQ(sub->url, "http://h/s?q=%ED%95%9C");
}

// A half filled form, kept and put back when its page is opened again.
constexpr const char* kHalfForm = R"H(<form><input id=who name=who value=me><textarea id=say name=say>dear</textarea><input id=n type=number name=n>
    <input id=yes type=checkbox name=yes><input id=no type=checkbox name=no checked>
    <input id=r1 type=radio name=r value=1 checked><input id=r2 type=radio name=r value=2>
    <select id=one name=one><option>a<option>b<option value=x>c</select>
    <select id=many name=many multiple><option selected>a<option>b<option>c</select></form>)H";
void fillHalf(const Document& doc, FormState& st) {
    st.setValue(byId(doc, "who"), "you\"\n: 3:한글");
    st.setValue(byId(doc, "say"), "line one\nline two");
    st.setValue(byId(doc, "n"), "42");
    st.activate(byId(doc, "yes"));
    st.activate(byId(doc, "no"));
    st.activate(byId(doc, "r2"));
    st.select(byId(doc, "one"), 2);
    st.choose(byId(doc, "many"), optionsOf(byId(doc, "many"))[2], true);
}

TEST(FormSnapshot, ComesBackInTheSamePage) {
    const auto doc = parseHtml(kHalfForm), again = parseHtml(kHalfForm);
    FormState st, now;
    EXPECT_EQ("", formSnapshot(doc->root(), st));
    fillHalf(*doc, st);
    const std::string kept = formSnapshot(doc->root(), st);
    restoreFormSnapshot(again->root(), now, kept);
    EXPECT_EQ("you\": 3:한글", now.value(byId(*again, "who")));
    EXPECT_EQ("line one\nline two", now.value(byId(*again, "say")));
    EXPECT_EQ("42", now.value(byId(*again, "n")));
    EXPECT_TRUE(now.checked(byId(*again, "yes")));
    EXPECT_FALSE(now.checked(byId(*again, "no")));
    EXPECT_FALSE(now.checked(byId(*again, "r1")));
    EXPECT_TRUE(now.checked(byId(*again, "r2")));
    EXPECT_EQ(2, now.selected(byId(*again, "one")));
    const auto many = optionsOf(byId(*again, "many"));
    EXPECT_TRUE(now.chosen(byId(*again, "many"), many[0]) && !now.chosen(byId(*again, "many"), many[1]) && now.chosen(byId(*again, "many"), many[2]));
    EXPECT_EQ(kept, formSnapshot(again->root(), now));   // (and is kept from there)
    // What's been touched meanwhile stays; put back as it was, it's nothing to keep.
    now.setValue(byId(*again, "who"), "third");
    restoreFormSnapshot(again->root(), now, kept);
    EXPECT_EQ("third", now.value(byId(*again, "who")));
}

TEST(FormSnapshot, NeverWhatIsSecret) {
    const auto doc = parseHtml(R"H(<input type=password name=a><input type=hidden name=b><input type=file name=c><input name=d autocomplete=off>
        <form autocomplete=OFF><input name=e></form><input name=f autocomplete=new-password><input name=g autocomplete=current-password>
        <input name=h autocomplete=one-time-code><input name=i autocomplete="section-a CC-Number"><input name=j autocomplete=cc-csc>
        <input name=user_passwd><input id=cardNumber><textarea name=k autocomplete=off></textarea><select name=l autocomplete=off><option>1<option>2</select>
        <input id=shown name=z><input id=fine name=fine>)H");
    const_cast<Node*>(byId(*doc, "shown"))->was_password = true;   // ("Show password")
    FormState st;
    std::vector<const Node*> todo{doc->root()};
    while (!todo.empty()) {
        const Node* n = todo.back();
        todo.pop_back();
        if (controlKind(n) == ControlKind::Select) st.select(n, 1);
        else if (controlKind(n) != ControlKind::None) st.setValue(n, "SECRET");
        todo.insert(todo.end(), n->children.begin(), n->children.end());
    }
    st.setValue(byId(*doc, "fine"), "fine");
    const std::string kept = formSnapshot(doc->root(), st);
    EXPECT_NE(std::string::npos, kept.find("fine"));
    EXPECT_EQ(std::string::npos, kept.find("SECRET"));
    // Nor into one that has become so.
    const auto now = parseHtml("<input id=fine name=fine autocomplete=off>");
    FormState other;
    restoreFormSnapshot(now->root(), other, kept);
    EXPECT_EQ("", other.value(byId(*now, "fine")));
}

TEST(FormSnapshot, OnlyIntoTheSamePage) {
    const auto put = [](const char* was, const char* is) {
        const auto a = parseHtml(was), b = parseHtml(is);
        FormState st, now;
        st.setValue(byId(*a, "q"), "typed");
        restoreFormSnapshot(b->root(), now, formSnapshot(a->root(), st));
        return now.value(byId(*b, "q"));
    };
    EXPECT_EQ("typed", put("<input id=q name=q value=1>", "<p>more</p><div><input id=q name=q value=1></div>"));
    EXPECT_EQ("2", put("<input id=q name=q value=1>", "<input id=q name=q value=2>"));
    EXPECT_EQ("1", put("<input id=q name=q value=1>", "<input id=q name=other value=1>"));
    EXPECT_EQ("", put("<input id=q name=q>", "<input id=q name=q type=email>"));
    EXPECT_EQ("", put("<input id=q name=q>", "<textarea id=q name=q></textarea>"));
    // Fields alike: only where there are as many.
    EXPECT_EQ("", put("<input name=x><input id=q name=q><input id=q name=q>", "<input name=x><input id=q name=q>"));
    // A list whose options aren't the ones there were.
    const auto a = parseHtml("<select id=s><option>1<option>2</select>"), b = parseHtml("<select id=s><option>1<option>3</select>");
    FormState st, now;
    st.select(byId(*a, "s"), 1);
    restoreFormSnapshot(b->root(), now, formSnapshot(a->root(), st));
    EXPECT_EQ(0, now.selected(byId(*b, "s")));
}

TEST(FormSnapshot, BoundsAndNonsense) {
    std::string html = "<input id=big name=big><input id=small name=small>";
    for (int i = 0; i < 20; ++i) html += "<input id=f" + std::to_string(i) + ">";
    const auto doc = parseHtml(html);
    FormState st;
    st.setValue(byId(*doc, "big"), std::string(20000, 'B'));
    st.setValue(byId(*doc, "small"), "s");
    for (int i = 0; i < 20; ++i) st.setValue(byId(*doc, "f" + std::to_string(i)), std::string(10000, 'f'));
    const std::string kept = formSnapshot(doc->root(), st);
    EXPECT_LE(kept.size(), kMaxSnapshotBytes);
    EXPECT_GT(kept.size(), 50000u);
    EXPECT_EQ(std::string::npos, kept.find('B'));
    FormState now;
    for (const std::string& bad : {std::string("nonsense"), std::string("fbx-form 1\n"), std::string("fbx-form 1\n99999999:x"), kept.substr(0, kept.size() - 1),
                                   std::string("fbx-form 1\n5:"), std::string("fbx-form 1\n0:0:"), std::string("fbx-form 1\n:::"), std::string(kMaxSnapshotBytes + 1, '1')})
        restoreFormSnapshot(doc->root(), now, bad);
    EXPECT_EQ("", now.value(byId(*doc, "small")));
    restoreFormSnapshot(nullptr, now, kept);
    EXPECT_EQ("", formSnapshot(nullptr, now));
}
