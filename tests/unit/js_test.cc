#include <thread>
// Our JavaScript engine: the language and its library, script in, value or error out.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <random>
#include <string>

#include <sys/capsicum.h>
#include <time.h>
#include <unistd.h>

#include "xweb/js.h"

using namespace fbx::xweb::js;

namespace {

// The script's last value as text, or "throws: <error>".
std::string run(const std::string& src) {
    Runtime rt;
    rt.setStepBudget(5'000'000);
    const Runtime::Result r = rt.evaluate(src);
    if (!r.ok) return "throws: " + r.error;
    if (r.value.isString()) return utf8(r.value.asString());
    return utf8(rt.toStringValue(r.value));
}

}  // namespace

// (In a process of its own, where nothing has asked for a letter's other case before.)
TEST(JsDeathTest, LettersHaveTheirCasesInTheSandbox) {
    testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_EXIT(
        {
            if (cap_enter() != 0) _exit(2);
            _exit(run("'\\u00e9\\u03b1\\u0436'.toUpperCase() === '\\u00c9\\u0391\\u0416' && '\\u00c9'.toLowerCase() === '\\u00e9'") == "true" ? 0 : 1);
        },
        testing::ExitedWithCode(0), "");
}

TEST(Js, AnOptionalMemberInParenthesesIsCalledOnItsObject) {
    const char* page = "const o = {x: 1, f() { return this?.x }, g: {x: 2, f() { return this.x }}}; let n; const e = f => { try { return f() } catch (x) { return x.name } };"
                       "[(o?.f)(), (o?.g.f)(), (o.g?.['f'])(), (o?.f)?.(), (n?.f)?.(), e(() => (n?.f)()), e(() => (n?.f.g)()), (o?.f)`a`, n?.f(), o?.nope?.()].join()";
    EXPECT_EQ(run(page), "1,2,2,1,,TypeError,TypeError,1,,");
    EXPECT_EQ(run(("(function () { " + std::string(page).insert(std::string(page).rfind("[(o?.f)"), "return ") + " })()").c_str()), "1,2,2,1,,TypeError,TypeError,1,,");
}

TEST(Js, ASuperMethodAsATag) {
    const char* page = "class A { t(s) { return s[0] + this.x } } class B extends A { x = 3; t() { return super.t`q` } }; const n = null;"
                       "[new B().t(), (() => { try { return (n?.f)`a` } catch (e) { return e.name } })()].join()";
    EXPECT_EQ(run(page), "q3,TypeError");
}

// In sloppy code a parameter and its place in `arguments` are one variable (an old plugin
// changes its first parameter, then passes `arguments` on).
TEST(Js, AParameterAndItsArgumentAreOne) {
    EXPECT_EQ(run("const all = function () { return [].join.call(arguments, '/') }; ["
                  "(function (a) { a = 9; return all.apply(this, arguments) })(1, 2),"
                  "(function (a, b) { var a = a || 5, c = arguments; b += 1; b++; a++; return all.apply(null, c) })(0, 2, 3),"
                  "(function (a, b) { [a, b] = [b, a]; return arguments[0] + '' + arguments[1] })(1, 2),"
                  "(function (a, b) { b = 3; return arguments.length + ',' + arguments[1] })(1),"
                  "(function (a) { arguments[0] = 5; return a })(1),"
                  "(function (a, b) { for (var i = 0; i < arguments.length; i++) arguments[i] *= 2; return a + b })(1, 2),"
                  "(function (a) { arguments[0]++; const f = () => a; return f() + a })(1),"
                  "(function (a) { a = 4; const f = () => a; return f() + ':' + arguments[0] })(1),"
                  "(function (a) { for (a of [7, 8]); return arguments[0] })(1),"
                  "(function (a) { delete arguments[0]; a = 2; return arguments[0] })(1),"
                  "(function (a, i) { a = a || {}; for (i = 1; i < arguments.length; i++) a[arguments[i]] = i; return Object.keys(a).join('') })(null, 0, 'x', 'y')"
                  "].join(' ')"),
              "9/2 6/4/3 21 1,undefined 5 6 4 4:4 8  1xy");
    EXPECT_EQ(run("[(function (a) { 'use strict'; a = 5; return arguments[0] })(1), (function (a, b = 1) { a = 5; return arguments[0] })(1),"
                  " (function (a) { let r = 0; for (let i = 0; i < 3000; i++) { a = i; r += arguments[0] } return r })(1)].join()"), "1,1,4498500");
}

TEST(Js, AStringsOwnKeysOnce) {
    EXPECT_EQ(run("[Object.keys('ab'), Object.values('ab'), Object.entries('ab').length, Reflect.ownKeys(Object.assign(new String('ab'), {x: 1, 5: 2}))].join(' ')"),
              "0,1 a,b 2 0,1,5,length,x");
}

TEST(Js, SomeOfEs2026) {
    EXPECT_EQ(run("const m = new Map([['a', 1]]); [m.getOrInsert('a', 2), m.getOrInsert('b', 3), m.getOrInsertComputed('c', k => k + k), m.size, new WeakMap().getOrInsert(m, 4)].join()"), "1,3,cc,3,4");
    EXPECT_EQ(run("[Math.sumPrecise([0.1, 0.2, 0.3]), Math.sumPrecise([1e308, 1e308, -1e308]), Math.sumPrecise([1e20, 0.1, -1e20]), Object.is(Math.sumPrecise([]), -0), Math.sumPrecise([Infinity, 1]), Math.sumPrecise([1e308, 1e308])].join()"), "0.6,1e+308,0.1,true,Infinity,Infinity");
    EXPECT_EQ(run("let closed = 0; const g = function* () { try { yield 1; yield 2 } finally { closed++ } }; const i = Iterator.concat([8], g(), 'never'.split('')); [i.next().value, i.next().value, i.return().done, i.next().done, closed, Iterator.concat().next().done].join()"), "8,1,true,true,1,true");
    EXPECT_EQ(run("[Error.isError(new TypeError('x')), Error.isError({__proto__: Error.prototype}), Error.isError()].join()"), "true,false,false");
}

TEST(Js, Arithmetic) {
    EXPECT_EQ(run("1 + 2 * 3"), "7");
    EXPECT_EQ(run("0.1 + 0.2"), "0.30000000000000004");
    EXPECT_EQ(run("'5' * '2'"), "10");
    EXPECT_EQ(run("'5' + 2"), "52");
    EXPECT_EQ(run("7 % -3"), "1");
    EXPECT_EQ(run("2 ** 3 ** 2"), "512");
    EXPECT_EQ(run("-7 >> 1"), "-4");
    EXPECT_EQ(run("-1 >>> 28"), "15");
    EXPECT_EQ(run("1 / 0"), "Infinity");
    EXPECT_EQ(run("0 / 0"), "NaN");
    EXPECT_EQ(run("123456789012345680000"), "123456789012345680000");
    EXPECT_EQ(run("1e21"), "1e+21");
    EXPECT_EQ(run("0.000001"), "0.000001");
    EXPECT_EQ(run("1e-7"), "1e-7");
}

// A descriptor's fields read in the standard's order, inherited ones as well; a getter's
// answer is what's used.
TEST(Js, DescriptorFieldsInOrder) {
    EXPECT_EQ(run("const seen = []; const d = {}; for (const k of ['set', 'get', 'writable', 'value', 'configurable', 'enumerable'])"
                  " Object.defineProperty(d, k, { get() { seen.push(k); return k === 'value' ? 7 : k === 'get' || k === 'set' ? undefined : true; }, configurable: true });"
                  " delete d.get; delete d.set; const o = {}; Object.defineProperty(o, 'x', d);"
                  " const g = Object.create({ value: 3, enumerable: true }); Object.defineProperty(o, 'y', g);"
                  " [seen.join(), o.x, Object.keys(o).join(), o.y].join(' ')"),
              "enumerable,configurable,value,writable 7 x,y 3");
}

TEST(Js, Equality) {
    EXPECT_EQ(run("null == undefined"), "true");
    EXPECT_EQ(run("null === undefined"), "false");
    EXPECT_EQ(run("'1' == 1"), "true");
    EXPECT_EQ(run("NaN == NaN"), "false");
    EXPECT_EQ(run("[1] == 1"), "true");
    EXPECT_EQ(run("({}) == '[object Object]'"), "true");
    EXPECT_EQ(run("Object.is(-0, 0)"), "false");
    EXPECT_EQ(run("'b' > 'a' && 'B' < 'a'"), "true");
}

TEST(Js, ScopesAndClosures) {
    EXPECT_EQ(run("let fs = []; for (let i = 0; i < 3; i++) fs.push(() => i); fs.map(f => f()).join()"), "0,1,2");
    EXPECT_EQ(run("var fs = []; for (var i = 0; i < 3; i++) fs.push(() => i); fs.map(f => f()).join()"), "3,3,3");
    EXPECT_EQ(run("f(); function f() { return 1 }"), "1");
    EXPECT_EQ(run("x; let x = 1"), "throws: ReferenceError: can't use 'x' before it's declared");
    EXPECT_EQ(run("const c = 1; c = 2"), "throws: TypeError: assignment to constant 'c'");
    EXPECT_EQ(run("{ let a = 1; { let a = 2; } a }"), "1");
    EXPECT_EQ(run("var o = (function () { var n = 0; return { inc: () => ++n }; })(); o.inc(); o.inc()"), "2");
    EXPECT_EQ(run("typeof notDeclared"), "undefined");
    EXPECT_EQ(run("notDeclared"), "throws: ReferenceError: notDeclared is not defined");
    EXPECT_EQ(run("(function () { 'use strict'; undeclared = 1; })()"), "throws: ReferenceError: undeclared is not defined");
    EXPECT_EQ(run("(function () { sloppy = 5; })(); sloppy"), "5");
}

TEST(Js, Functions) {
    EXPECT_EQ(run("function f(a, b = a + 1, ...r) { return [a, b, r.length]; } f(1).join() + ';' + f(1, 5, 7, 8).join()"), "1,2,0;1,5,2");
    EXPECT_EQ(run("function f() { return arguments.length; } f(1, 2, 3)"), "3");
    EXPECT_EQ(run("(function () { return this; }).call(5) instanceof Number"), "true");
    EXPECT_EQ(run("(function () { 'use strict'; return this; }).call(5)"), "5");
    EXPECT_EQ(run("var o = { n: 2, f() { return [1, 2].map(x => x * this.n); } }; o.f().join()"), "2,4");
    EXPECT_EQ(run("function f(a, b) { return a + b; } f.bind(null, 2)(3) + f.apply(null, [4, 5]) + f.length"), "16");
    EXPECT_EQ(run("var f = function g() { return typeof g; }; f()"), "function");
    EXPECT_EQ(run("let named = () => 1; named.name"), "named");
    EXPECT_EQ(run("function r() { return r(); } r()"), "throws: RangeError: too much recursion");
    // An object's text, which nothing else holds, was read after it was gone.
    EXPECT_EQ(run("escape({}) + unescape({}) + unescape({ toString: () => '%u0041'.repeat(20) })"), "%5Bobject%20Object%5D[object Object]" + std::string(20, 'A'));
    // A proxy above its own target: every lookup of what isn't there goes round for ever.
    for (const char* what : {"p.x", "p.x = 1", "'x' in p", "for (const k in p);", "p instanceof Array", "`${p}`", "Object.create(p).x",
                             "Object.prototype.isPrototypeOf.call({}, p)"})
        EXPECT_EQ(run(std::string("const p = new Proxy({}, {}); Object.setPrototypeOf(p, p); ") + what), "throws: RangeError: too much recursion") << what;
}

TEST(Js, ObjectsAndDestructuring) {
    EXPECT_EQ(run("const {a, b: {c}, d = 4, ...rest} = {a: 1, b: {c: 2}, e: 5, f: 6}; [a, c, d, Object.keys(rest)].join()"), "1,2,4,e,f");
    EXPECT_EQ(run("let [x, , y = 3, ...z] = [1, 2, undefined, 4, 5]; [x, y, z.join('')].join()"), "1,3,45");
    EXPECT_EQ(run("let a = 1, b = 2; [a, b] = [b, a]; a * 10 + b"), "21");
    EXPECT_EQ(run("const k = 'dyn'; ({[k + 1]: 1, ['x']: 2}).dyn1"), "1");
    EXPECT_EQ(run("({ get v() { return 7; }, set v(x) { this.w = x; } }).v"), "7");
    EXPECT_EQ(run("const o = {}; Object.defineProperty(o, 'x', { value: 1 }); o.x = 2; o.x"), "1");
    EXPECT_EQ(run("'use strict'; const o = Object.freeze({x: 1}); o.x = 2"), "throws: TypeError: can't assign to read-only property 'x'");
    EXPECT_EQ(run("const p = { hi() { return 'p'; } }; const c = Object.create(p); c.hi() + Object.getPrototypeOf(c).hi()"), "pp");
    EXPECT_EQ(run("JSON.stringify(Object.entries({a: 1, 2: 'b', 1: 'c'}))"), "[[\"1\",\"c\"],[\"2\",\"b\"],[\"a\",1]]");
    EXPECT_EQ(run("null.x"), "throws: TypeError: can't read property 'x' of null");
    EXPECT_EQ(run("const o = {a: {b: null}}; [o?.a?.b?.c, o.x?.y.z, o.a?.['b']].join('|')"), "||");
    EXPECT_EQ(run("const {x} = null"), "throws: TypeError: can't destructure null");
}

TEST(Js, Classes) {
    EXPECT_EQ(run(R"JS(
        class A { constructor(x) { this.x = x; } get double() { return this.x * 2; } static of(x) { return new A(x); } }
        class B extends A { y = 10; constructor() { super(3); } get double() { return super.double + this.y; } }
        const b = new B(); [b.double, A.of(4).double, b instanceof A, Object.getPrototypeOf(B) === A].join())JS"),
              "16,8,true,true");
    EXPECT_EQ(run("class C {} C()"), "throws: TypeError: a class constructor must be called with new");
    EXPECT_EQ(run("class D extends Object { constructor() { this.x = 1; } } new D()"), "throws: ReferenceError: super() must be called before using this");
    EXPECT_EQ(run("class E extends Error { constructor(m) { super(m); this.name = 'E'; } } String(new E('boom'))"), "E: boom");
    EXPECT_EQ(run("class F { static count = 3; } F.count"), "3");
    // Array methods make their results with the array's species (core-js checks it).
    EXPECT_EQ(run("const a = [1, 2]; a.constructor = {}; a.constructor[Symbol.species] = function (n) { this.made = n; };"
                  " const r = a.map(x => x * 2); r.made + ',' + r[1] + ',' + (r instanceof Array)"), "2,4,false");
    EXPECT_EQ(run("class MyArray extends Array {} const m = MyArray.from([1, 2, 3]);"
                  " [m.slice(1) instanceof MyArray, m.filter(Boolean) instanceof MyArray, m.concat([4]).length, Array[Symbol.species] === Array].join()"),
              "true,true,4,true");
    EXPECT_EQ(run("const o = {length: 2, 0: 'x', 1: 'y', [Symbol.isConcatSpreadable]: true}; const n = [9]; n[Symbol.isConcatSpreadable] = false;"
                  " JSON.stringify([0].concat(o, n).map(v => Array.isArray(v) ? 'arr' : v))"), "[0,\"x\",\"y\",\"arr\"]");
    // A field's initializer sees the class's scope, not its constructor's parameters
    // (Lenis: `animate = new n` beside a parameter `n`).
    EXPECT_EQ(run("let n = 1; class G { a = n; constructor(n) { this.b = n; } } const g = new G(2); g.a + ',' + g.b"), "1,2");
    EXPECT_EQ(run("let n = 1; class H extends Object { a = n; constructor(n) { super(); this.b = n; } } const h = new H(2); h.a + ',' + h.b"), "1,2");
    EXPECT_EQ(run("class I { a = 5; b = this.a + 1; c = () => this.b; } new I().c()"), "6");
}

TEST(Js, ControlFlow) {
    EXPECT_EQ(run("let s = ''; outer: for (const i of [1, 2, 3]) { for (const j of [1, 2]) { if (j == 2) continue outer; if (i == 3) break outer; s += i; } } s"), "12");
    EXPECT_EQ(run("let s = ''; switch (2) { case 1: s += 'a'; case 2: s += 'b'; case 3: s += 'c'; break; default: s += 'd'; } s"), "bc");
    EXPECT_EQ(run("function f() { try { return 'try'; } finally { log = 'finally'; } } var log; f() + log"), "tryfinally");
    EXPECT_EQ(run("function f() { try { throw 1; } catch (e) { return e + 1; } } f()"), "2");
    EXPECT_EQ(run("let n = 0; do { n++; } while (n < 5); n"), "5");
    EXPECT_EQ(run("let s = ''; for (const k in {a: 1, b: 2}) s += k; s"), "ab");
    EXPECT_EQ(run("let s = ''; for (const c of 'h😀') s += '[' + c + ']'; s"), "[h][😀]");
    EXPECT_EQ(run("throw new RangeError('nope')"), "throws: RangeError: nope");
    EXPECT_EQ(run("throw 'plain'"), "throws: Uncaught plain");
}

TEST(Js, Library) {
    EXPECT_EQ(run("[3, 1, 10, 2].sort().join()"), "1,10,2,3");
    EXPECT_EQ(run("[3, 1, 10, 2].sort((a, b) => a - b).join()"), "1,2,3,10");
    EXPECT_EQ(run("[1, 2, 3, 4].filter(x => x % 2).map(x => x * 10).reduce((a, b) => a + b)"), "40");
    EXPECT_EQ(run("[1, [2, [3, [4]]]].flat(2).length"), "4");
    EXPECT_EQ(run("Array.from({length: 3}, (_, i) => i).concat([9]).slice(-2).join()"), "2,9");
    EXPECT_EQ(run("const a = [1, 2, 3, 4, 5]; a.splice(1, 2, 'x'); a.join()"), "1,x,4,5");
    EXPECT_EQ(run("[NaN].includes(NaN) + ',' + [NaN].indexOf(NaN)"), "true,-1");
    EXPECT_EQ(run("' padded '.trim().padStart(8, '*').toUpperCase()"), "**PADDED");
    EXPECT_EQ(run("'a-b-c'.split('-', 2).join() + 'xyz'.replace('y', '[$&]') + 'aaa'.replaceAll('a', 'b')"), "a,bx[y]zbbb");
    EXPECT_EQ(run("String.fromCodePoint(0x1F600).length + 'abc'.at(-1) + 'abc'.codePointAt(1)"), "2c98");
    EXPECT_EQ(run("[parseInt('08'), parseInt('ff', 16), parseFloat('.5e1x'), Number(''), Number('0b101'), Number('12px')].join()"), "8,255,5,0,5,NaN");
    EXPECT_EQ(run("[(255).toString(2), (0.5).toString(16), (1234.5678).toFixed(2), (0.00001).toPrecision(2), (12345).toLocaleString()].join(' ')"), "11111111 0.8 1234.57 0.000010 12,345");
    EXPECT_EQ(run("const a = [1234.5, null, 'x', [5678]]; a.push(a); a.toLocaleString() + ' ' + [{toLocaleString(l, o) { return l + o; }}].toLocaleString('ko', 7) + ' ' + new Float64Array([4321]).toLocaleString()"), "1,234.5,,x,5,678, ko7 4,321");
    EXPECT_EQ(run("[Math.round(2.5), Math.round(-2.5), Math.max(), Math.min(1, -0) === 0, Math.trunc(-4.7), Math.sign(-3)].join()"), "3,-2,-Infinity,true,-4,-1");
    EXPECT_EQ(run("JSON.stringify({a: [1, 'two', null, undefined, () => 1], b: undefined, c: {d: true}}, null, 1)"),
              "{\n \"a\": [\n  1,\n  \"two\",\n  null,\n  null,\n  null\n ],\n \"c\": {\n  \"d\": true\n }\n}");
    EXPECT_EQ(run("JSON.parse('{\"a\":[1,2,{\"b\":\"\\\\u00e9\"}]}', (k, v) => typeof v === 'number' ? v * 10 : v).a.join()"), "10,20,[object Object]");
    EXPECT_EQ(run("JSON.parse('{bad}')"), "throws: SyntaxError: JSON.parse: unexpected input at position 1");
    EXPECT_EQ(run("const m = new Map([[1, 'a']]); m.set(NaN, 'n').set(1, 'b'); [m.size, m.get(1), m.get(NaN), [...m.keys()].length].join()"), "2,b,n,2");
    EXPECT_EQ(run("const s = new Set('hello'); s.delete('l'); [...s].join('')"), "heo");
    EXPECT_EQ(run("encodeURIComponent('a b/ö') + decodeURI('%41%2F')"), "a%20b%2F%C3%B6A%2F");
    EXPECT_EQ(run("const s = Symbol('d'); const o = {[s]: 1}; [o[s], s.description, typeof s, Object.keys(o).length].join()"), "1,d,symbol,0");
    EXPECT_EQ(run("const t = (s, ...v) => s.raw.join('|') + v.join(); t`a${1}b${2}`"), "a|b|1,2");
    EXPECT_EQ(run("Object.prototype.toString.call([]) + Object.prototype.toString.call(null)"), "[object Array][object Null]");
}

TEST(Js, SyntaxErrors) {
    EXPECT_EQ(run("let let = 1"), "throws: SyntaxError: let can't be a name here (line 1)");
    EXPECT_EQ(run("1 +"), "throws: SyntaxError: unexpected end of script (line 1)");
    EXPECT_EQ(run("a ?? b || c"), "throws: SyntaxError: ?? can't be mixed with && or || without parentheses (line 1)");
    EXPECT_EQ(run("'unterminated"), "throws: SyntaxError: unterminated string (line 1)");
    EXPECT_EQ(run("var x = 1\nvar y = 2\nx + y"), "3");   // semicolons inserted
    EXPECT_EQ(run("function f() { return\n1 } f()"), "undefined");
}

TEST(Js, Limits) {
    // A loop that never ends is stopped; so is too much memory or nesting.
    // Where it was stopped, to know which script.
    EXPECT_EQ(run("while (true) {}"), "throws: Stopped: the script ran too long (script:1:14)");
    EXPECT_EQ(run("for (;;) { try { } catch (e) { } }"), "throws: Stopped: the script ran too long (script:1:10)");
    std::string deep(5000, '(');
    deep += "1" + std::string(5000, ')');
    EXPECT_EQ(run(deep), "throws: SyntaxError: too deeply nested (line 1, column 800)");
    EXPECT_EQ(run("let s = 'x'; while (true) s += s"), "throws: RangeError: string too long");
    EXPECT_EQ(run("new Array(1e9)"), "throws: RangeError: array too long");
    EXPECT_EQ(run("const a = []; a.length = 4294967296"), "throws: RangeError: invalid array length");
}

TEST(Js, GarbageCollection) {
    Runtime rt;
    ASSERT_TRUE(rt.evaluate("var keep = {n: 1}; for (let i = 0; i < 10000; i++) { ({a: [i]}); }").ok);
    const size_t before = rt.heapSize();
    rt.collectGarbage();
    EXPECT_LT(rt.heapSize(), before - 5000);
    const Runtime::Result r = rt.evaluate("keep.n + 1");
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(rt.toNumber(r.value), 2);
}

TEST(Js, Console) {
    Runtime rt;
    std::string got;
    rt.setConsole([&](std::string_view level, const std::string& text) { got += std::string(level) + ":" + text + ";"; });
    ASSERT_TRUE(rt.evaluate("console.log('a', 1, {x: [2]}); console.error(new TypeError('t'))").ok);
    EXPECT_EQ(got, "log:a 1 {\"x\":[2]};error:TypeError: t (script:1:59);");
}

TEST(Js, Fuzz) {
    // Mangled scripts never crash or hang: they throw, or stop at the budget.
    const std::string corpus[] = {
        "function f(a,b=1,...c){return [a,b,c]}f(1,2,3)", "class A extends (class{}){#p=1;static s;get x(){return 1}}new A().x",
        "for(let i=0;i<3;i++)for(const k in {a:1})for(const v of [1,2]);", "({a,b:[c,...d]={},...e}=x=>x?.y??`t${1}`)",
        "label:{try{throw 1}catch({e}){}finally{break label}}", "var o={get[1](){},set a(v){},async*g(){},m(){}};o",
        "switch(1){case 1:default:let q;}", "a=>b=>c=>d", "new new X()()", "x = /re/g.test(y)", "'\\u{10FFFF}\\x41\\101'",
    };
    std::mt19937 rng(5);
    for (int round = 0; round < 3000; ++round) {
        std::string s = corpus[rng() % std::size(corpus)];
        const int edits = 1 + rng() % 6;
        for (int e = 0; e < edits && !s.empty(); ++e) {
            const size_t at = rng() % s.size();
            switch (rng() % 4) {
                case 0: s.erase(at, 1 + rng() % 3); break;
                case 1: s.insert(at, 1, "(){}[]`'\"/\;,.=>?:#*-+!~"[rng() % 23]); break;
                case 2: s[at] = static_cast<char>(rng() % 256); break;
                default: s.insert(at, s.substr(rng() % s.size(), rng() % 8)); break;
            }
        }
        (void)run(s);
    }
    // Pathological shapes.
    (void)run(std::string(100000, '['));
    (void)run(std::string(100000, '{'));
    (void)run("x" + std::string(50000, '.') );
    (void)run(std::string(20000, '!') + "1");
    (void)run("`" + std::string(20000, '$') + "{");
    (void)run("a" + std::string(30000, '?') );
    std::string chain = "0";
    for (int i = 0; i < 10000; ++i) chain += "+0";
    EXPECT_EQ(run(chain), "0");
}

TEST(Js, RegExpMatching) {
    EXPECT_EQ(run("'2024-11-08'.match(/(\\d+)-(\\d+)-(\\d+)/).slice(1).join()"), "2024,11,08");
    EXPECT_EQ(run("/(?<y>\\d{4})-(?<m>\\d\\d)/.exec('on 2020-05').groups.m"), "05");
    EXPECT_EQ(run("[.../(a)|(b)/.exec('b')].map(String).join()"), "b,undefined,b");
    // Captures inside a repeat are cleared each time round; an empty round ends the loop.
    EXPECT_EQ(run("/(z)((a+)?(b+)?(c))*/.exec('zaacbbbcac').map(String).join()"), "zaacbbbcac,z,ac,a,undefined,c");
    EXPECT_EQ(run("/(a*)*b/.test('aaac')"), "false");
    EXPECT_EQ(run("[/<(.*?)>/.exec('<a><b>')[1], /<(.*)>/.exec('<a><b>')[1], /x{2,3}?/.exec('xxxx')[0]].join()"), "a,a><b,xx");
    EXPECT_EQ(run("[/(?<=\\$)\\d+/.exec('cost $42')[0], /(?<!\\$)\\b\\d+/.exec('$42 or 17')[0], /\\d+(?!%)/.exec('50%')[0]].join()"), "42,17,5");
    EXPECT_EQ(run("/(?=(a+))a*b\\1/.exec('baaabac')[0]"), "aba");
    EXPECT_EQ(run("/^(\\w+)\\s\\1$/.test('hello hello')"), "true");
    EXPECT_EQ(run("[/^abc$/m.test('x\\nabc'), /a.c/s.test('a\\nc'), /a.c/.test('a\\nc'), /σ/i.test('Σ'), /é/i.test('É')].join()"),
              "true,true,false,true,true");
    EXPECT_EQ(run("[/^.$/u.test('😀'), /^.$/.test('😀'), /\\u{1F600}/u.test('😀'), /\\p{L}+/u.exec('12 héllo')[0]].join()"),
              "true,false,true,héllo");
    // The web's leniency outside unicode mode.
    EXPECT_EQ(run("[/a{/.test('a{'), /]/.test(']'), /\\101/.test('A'), /\\8/.test('8'), /[\\w-.]+/.exec('a.b-c d')[0], /\\k/.test('k')].join()"),
              "true,true,true,true,a.b-c,true");
    EXPECT_EQ(run("const g = /o/g; [g.test('foo'), g.lastIndex, g.test('foo'), g.lastIndex, g.test('foo'), g.lastIndex].join()"),
              "true,2,true,3,false,0");
    EXPECT_EQ(run("const y = /o/y; [y.test('foo'), (y.lastIndex = 1, y.test('foo'))].join()"), "false,true");
}

TEST(Js, RegExpStrings) {
    EXPECT_EQ(run("'a1b2c3'.replace(/\\d/g, d => d * 2)"), "a2b4c6");
    EXPECT_EQ(run("'John Smith'.replace(/(\\w+)\\s(\\w+)/, '$2, $1')"), "Smith, John");
    EXPECT_EQ(run("'2020-05'.replace(/(?<y>\\d{4})-(?<m>\\d\\d)/, '$<m>/$<y>')"), "05/2020");
    EXPECT_EQ(run("'abc'.replace(/b/, \"[$`|$&|$']\")"), "a[a|b|c]c");
    EXPECT_EQ(run("[...'a1b22c333'.matchAll(/\\d+/g)].map(m => m[0] + '@' + m.index).join()"), "1@1,22@3,333@6");
    EXPECT_EQ(run("JSON.stringify(['a, b,c'.split(/\\s*,\\s*/), 'abc'.split(/(b)/), ''.split(/x/), 'test'.split(/(?:)/, 2)])"),
              R"([["a","b","c"],["a","b","c"],[""],["t","e"]])");
    EXPECT_EQ(run("['aXbX'.match(/x/gi).join(), 'abc'.search(/c/), 'abc'.match(/z/), 'aaa'.replaceAll(/a/g, 'b')].join('|')"), "X,X|2||bbb");
    EXPECT_EQ(run("/(\\d+)/.exec('ab 42'); RegExp.$1"), "42");
    EXPECT_EQ(run("[String(/a\\/b/g), new RegExp('a/b').source, String(new RegExp('')), new RegExp(/ab/g, 'i').flags].join()"),
              "/a\\/b/g,a\\/b,/(?:)/,i");
    EXPECT_EQ(run("Object.prototype.toString.call(/x/)"), "[object RegExp]");
    EXPECT_EQ(run("class R extends RegExp {} const r = new R('x', 'g'); [r instanceof R, r.test('x'), r.flags].join()"), "true,true,g");
    // A page's own matcher object, through the Symbol methods.
    EXPECT_EQ(run("'abc'.replace({ [Symbol.replace](s, w) { return s + w; } }, '!')"), "abc!");
}

TEST(Js, RegExpErrorsAndLimits) {
    EXPECT_EQ(run("/(/"), "throws: SyntaxError: invalid regular expression: unterminated group (line 1)");
    EXPECT_EQ(run("new RegExp('a', 'gg')"), "throws: SyntaxError: Invalid regular expression flags 'gg'");
    EXPECT_EQ(run("try { new RegExp('[b-a]') } catch (e) { e.name }"), "SyntaxError");
    EXPECT_EQ(run("try { /\\p{L}/u.test('x') && new RegExp('\\\\p{', 'u') } catch (e) { e.name }"), "SyntaxError");
    EXPECT_EQ(run("try { 'x'.matchAll(/x/) } catch (e) { e.name }"), "TypeError");
    // Catastrophic backtracking stops at the step budget, not never.
    EXPECT_NE(run("/(a+)+b/.test('a'.repeat(40) + 'cb')").find("ran too long"), std::string::npos);
    // A long text is fine: simple repeats don't stack a frame per character.
    EXPECT_EQ(run("const s = 'x'.repeat(1 << 20) + 'y'; [/x*y/.exec(s)[0].length, /(?:x|z)*?y/.test(s), s.split(/x/).length].join()"),
              "1048577,true,1048577");
    EXPECT_EQ(run("var a = ['x']; a.foo = 1; a.index = 2; [a.foo, a.index, a.length].join()"), "1,2,1");
}

// The v flag's sets, one name in several alternatives, and flags for a part: each used to
// be a syntax error, and with it the page's whole script.
TEST(Js, RegExpSets) {
    const auto all = [](const std::string& re, const std::string& text) { return run("('" + text + "'.match(" + re + ") || ['none']).join()"); };
    EXPECT_EQ(all(R"(/[\p{L}--[a-z]]/gv)", "aBcD1"), "B,D");
    EXPECT_EQ(all(R"(/[\w&&\d]+/gv)", "ab12c3"), "12,3");
    EXPECT_EQ(all(R"(/[[a-z]--[aeiou]--y]+/gv)", "syzygy tea"), "s,z,g,t");
    EXPECT_EQ(all(R"(/[[a-c][x-z]5]+/gv)", "abmyz5"), "ab,yz5");
    EXPECT_EQ(all(R"(/[^\d[a-c]]+/gv)", "a1xyzb"), "xyz");
    EXPECT_EQ(all(R"(/[^[a-z]--[b]]+/gv)", "abc"), "b");
    EXPECT_EQ(all(R"(/[\q{abc|d|ab}x]/gv)", "abcabdx"), "abc,ab,d,x");
    EXPECT_EQ(all(R"(/[\q{abc|d}--\q{abc}]/gv)", "abcd"), "d");
    EXPECT_EQ(all(R"(/(?<=[\w--\d])\d/gv)", "a1 22b3"), "1,3");
    EXPECT_EQ(all(R"(/[[a-z]--[k]]+/giv)", "AKb"), "A,b");
    EXPECT_EQ(all(R"(/[]|[^]/gv)", "ab"), "a,b");
    EXPECT_EQ(run(R"(['[a--b&&c]', '[a&&&b]', '[(]', '[a||b]', '[^\\q{ab}]', '[a-z--b]', '[a'].map((p) => { try { new RegExp(p, 'v'); return p; } catch (e) { return e.name[0]; } }).join())"), "S,S,S,S,S,S,S");
    const std::string family = "👨‍👩‍👧", korea = "🇰🇷";
    EXPECT_EQ(all(R"(/\p{RGI_Emoji}/gv)", "a" + family + korea + "1"), family + "," + korea);
    EXPECT_EQ(all(R"(/[\p{RGI_Emoji}a]/gv)", "a" + family + korea + "1"), "a," + family + "," + korea);
    EXPECT_EQ(all(R"(/\p{RI}{2}/gu)", "x" + korea), korea);
}

TEST(Js, RegExpNamesAndPartFlags) {
    EXPECT_EQ(run(R"(['2024-05', '05/2024'].map((s) => { const g = /(?<y>\d{4})-(?<m>\d\d)|(?<m>\d\d)\/(?<y>\d{4})/.exec(s).groups; return Object.keys(g) + g.y + g.m; }).join(' '))"), "y,m202405 y,m202405");
    EXPECT_EQ(run(R"([/(?:(?<q>')|(?<q>"))x\k<q>/.test('"x"'), /(?:(?<q>')|(?<q>"))x\k<q>/.test('"x\'')].join())"), "true,false");
    EXPECT_EQ(run(R"('05/2024'.replace(/(?<y>\d{4})-|(?<m>\d\d)\/(?<y>\d{4})/, '$<y>.$<m>'))"), "2024.05");
    EXPECT_EQ(run(R"(['(?<a>x)(?<a>y)', '(?<a>(?<a>y))', '(?:(?<a>x)|y)(?<a>z)', '(?<a>x)(?:y|(?<a>z))', '(?ii:a)', '(?i-i:a)', '(?-:a)', '(?g:a)'].map((p) => { try { new RegExp(p); return p; } catch (e) { return e.name[0]; } }).join())"),
              "S,S,S,S,S,S,S,S");
    EXPECT_EQ(run(R"([/(?i:a)b/.test('Ab'), /(?i:a)b/.test('AB'), /(?-i:a)b/i.test('aB'), /(?-i:a)b/i.test('AB'), /(?s:.)/.test('\n'), /(?m:^b)/.test('a\nb'), /(?i:x)/.exec('aX').index, /(?m:^)b/.exec('a\nb').index].join())"),
              "true,false,true,false,true,true,1,2");
}

TEST(Js, RegExpFuzz) {
    // Mangled patterns compile or throw a SyntaxError, and every one runs to an answer.
    const std::string corpus[] = {
        "(?<y>\\d{4})-(?<m>\\d\\d)", "^(?:a|b)*?c$", "(?<=\\$)\\d+(?!%)", "[\\w-.]+@[^\\s]{2,}", "(a*)*b\\1\\k<n>(?<n>x)",
        "\\p{Lu}\\P{N}[\\u{1F600}-\\u{1F64F}]", "a{2,3}?b+?c*?[^]$", "[[a-z]--[k]&&\\d\\q{ab|c}]+(?<=[^\\w--x])", "(?i:a)(?:(?<n>b)|(?<n>c))\\k<n>\\p{RGI_Emoji}", "\\cJ\\x41\\u0042\\101\\0[\\b]",
    };
    const char* flags[] = {"", "g", "i", "u", "giu", "msy", "dv", "v", "iv"};
    std::mt19937 rng(61);
    for (int round = 0; round < 3000; ++round) {
        std::string p = corpus[rng() % std::size(corpus)];
        const int edits = 1 + rng() % 5;
        for (int e = 0; e < edits && !p.empty(); ++e) {
            const size_t at = rng() % p.size();
            switch (rng() % 4) {
                case 0: p.erase(at, 1 + rng() % 3); break;
                case 1: p.insert(at, 1, "()[]{}?*+|^$\\.-<>=!:,"[rng() % 21]); break;
                case 2: p[at] = static_cast<char>(32 + rng() % 95); break;
                default: p.insert(at, p.substr(rng() % p.size(), rng() % 6)); break;
            }
        }
        std::string escaped;
        for (char c : p) {
            if (c == '\\' || c == '\'') escaped += '\\';
            escaped += c;
        }
        const std::string r = run("try { const re = new RegExp('" + escaped + "', '" + flags[rng() % std::size(flags)] +
                                  "'); [re.exec('aab$42 Hé 😀 2020-05 x@yy.zz'), 'aXb'.replace(re, '$1'), 'a,b'.split(re)].length } "
                                  "catch (e) { e.name }");
        EXPECT_TRUE(r == "3" || r == "SyntaxError" || r.find("ran too long") != std::string::npos) << p << " -> " << r;
    }
    // Pathological shapes.
    EXPECT_EQ(run("try { new RegExp('('.repeat(100000)) } catch (e) { e.name }"), "SyntaxError");
    EXPECT_EQ(run("new RegExp('(?:a{1000}){1000}').test('a'.repeat(1000000))"), "true");   // single-character repeats stay small
    EXPECT_EQ(run("try { new RegExp('(?:(?:a|b){1000}){1000}') } catch (e) { e.message }"),
              "Invalid regular expression: /(?:(?:a|b){1000}){1000}/: regular expression too large");
    EXPECT_EQ(run("new RegExp('(?:'.repeat(400) + 'x' + ')'.repeat(400)).test('x')"), "true");
}

namespace {

// Runs a script, then its promise jobs; what it logged, one line each.
std::string runAsync(const std::string& src) {
    Runtime rt;
    rt.setStepBudget(5'000'000);
    std::string out;
    rt.setConsole([&](std::string_view, const std::string& text) { out += text + "\n"; });
    rt.setErrorReporter([&](const std::string& message) { out += "! " + message + "\n"; });
    const Runtime::Result r = rt.evaluate(src);
    if (!r.ok) out += "throws: " + r.error + "\n";
    rt.runJobs();
    return out;
}

}  // namespace

TEST(Js, Generators) {
    EXPECT_EQ(run("function* g() { const x = yield 1; yield x * 2; return 'end'; } const it = g();"
                  "[it.next().value, it.next(5).value, it.next().value, it.next().done].join()"), "1,10,end,true");
    EXPECT_EQ(run("function* nat() { let i = 0; while (true) yield i++; } const out = []; for (const n of nat()) { if (n > 3) break; out.push(n); } out.join()"), "0,1,2,3");
    EXPECT_EQ(run("let fin = 0; function* g() { try { yield 1; yield 2; } finally { fin++; } } for (const v of g()) break; fin"), "1");
    EXPECT_EQ(run("function* g() { try { yield 1; } catch (e) { yield 'caught ' + e; } } const it = g(); it.next(); it.throw('x').value"), "caught x");
    EXPECT_EQ(run("function* g() { try { yield 1; } finally { yield 'cleanup'; } } const it = g(); it.next(); [it.return(7).value, it.next().value].join()"), "cleanup,7");
    EXPECT_EQ(run("function* inner() { const r = yield 'a'; return r + '!'; } function* outer() { const v = yield* inner(); yield v; }"
                  "const it = outer(); [it.next().value, it.next('b').value].join()"), "a,b!");
    EXPECT_EQ(run("const [a, , b, ...rest] = (function* () { yield 1; yield 2; yield 3; yield 4; yield 5; })(); [a, b, rest].join()"), "1,3,4,5");
    EXPECT_EQ(run("function* g() { yield 1; } const it = g(); Object.prototype.toString.call(it) + ' ' + (it[Symbol.iterator]() === it)"), "[object Generator] true");
    EXPECT_EQ(run("function* g() { yield g2.next(); } const g2 = g(); g2.next()"), "throws: TypeError: the generator is already running");
    EXPECT_EQ(run("class C { *[Symbol.iterator]() { yield 'x'; yield 'y'; } } [...new C()].join('')"), "xy");
}

TEST(Js, AsyncFunctionsAndPromises) {
    EXPECT_EQ(runAsync("async function f(x) { console.log('start'); const y = await x; console.log('got ' + y); return y * 2; }"
                       "f(Promise.resolve(21)).then(v => console.log('result ' + v)); console.log('sync end');"),
              "start\nsync end\ngot 21\nresult 42\n");
    // The order of jobs, as the specification has it.
    EXPECT_EQ(runAsync("const o = []; Promise.resolve().then(() => o.push(1)).then(() => o.push(3)); Promise.resolve().then(() => o.push(2));"
                       "(async () => { o.push('a'); await null; o.push('b'); })();"
                       "Promise.resolve().then(() => Promise.resolve().then(() => console.log(o.join(''))));"),
              "a12b3\n");
    EXPECT_EQ(runAsync("(async () => { try { await Promise.reject(new TypeError('boom')); } catch (e) { console.log('caught ' + e.message); } finally { console.log('finally'); } })()"),
              "caught boom\nfinally\n");
    EXPECT_EQ(runAsync("Promise.all([1, Promise.resolve(2), new Promise(r => r(3))]).then(v => console.log(v.join()));"
                       "Promise.allSettled([Promise.reject(1), 2]).then(v => console.log(v.map(e => e.status).join()));"
                       "Promise.any([Promise.reject(1), Promise.reject(2)]).catch(e => console.log(e.name + ' ' + e.errors.join()));"
                       "Promise.race([new Promise(() => {}), Promise.resolve('fast')]).then(v => console.log(v));"),
              "1,2,3\nrejected,fulfilled\nAggregateError 1,2\nfast\n");   // race settles a tick later, as the spec has it
    EXPECT_EQ(runAsync("const {promise, resolve} = Promise.withResolvers(); promise.then(v => console.log(v)); resolve('later');"
                       "Promise.resolve(1).finally(() => console.log('fin')).then(v => console.log('kept ' + v));"),
              "later\nfin\nkept 1\n");
    EXPECT_EQ(runAsync("const thenable = { then(r) { r('from thenable'); } }; (async () => console.log(await thenable))();"),
              "from thenable\n");
    EXPECT_EQ(runAsync("new Promise((_, reject) => reject(new Error('nobody listens')));"),
              "! Uncaught (in promise) Error: nobody listens (script:1:44)\n");
    EXPECT_EQ(runAsync("async function* g() { yield 1; await null; yield 2; } (async () => { const o = []; for await (const v of g()) o.push(v);"
                       "for await (const v of [Promise.resolve('p'), 'q']) o.push(v); console.log(o.join()); })()"),
              "1,2,p,q\n");
    EXPECT_EQ(runAsync("class P extends Promise {} const p = P.resolve(1).then(x => x); console.log(p instanceof P, Object.prototype.toString.call(p))"),
              "true [object Promise]\n");
    EXPECT_EQ(runAsync("async function r(n) { return n === 0 ? 0 : 1 + await r(n - 1); } r(200).then(v => console.log(v))"), "200\n");
}

TEST(Js, Modules) {
    Runtime rt;
    std::map<std::string, std::string> files = {
        {"https://m.test/lib/a.js", "export let count = 0; export function inc() { count++; } export default function () { return 'def'; }"},
        {"https://m.test/lib/b.js", "export { count as total } from './a.js'; export * from './c.js';"},
        {"https://m.test/lib/c.js", "export const cc = 'C'; await null;"},
        {"https://m.test/lib/cyc.js", "import { main } from '../main.js'; export const fromCycle = () => typeof main;"},
        {"https://m.test/dyn.js", "export const x = 42;"},
    };
    int fetches = 0;
    rt.setModuleLoader([&](const std::string& url, std::function<void(ModuleSource)> done) {
        ++fetches;
        const auto it = files.find(url);
        done(it == files.end() ? ModuleSource{false, {}, "not found"} : ModuleSource{true, it->second, {}});
    });
    std::string out;
    rt.setConsole([&](std::string_view, const std::string& text) { out += text + "\n"; });
    bool finished = false;
    rt.evaluateModule(R"(
        import def, { count, inc } from './lib/a.js';
        import * as ns from './lib/a.js';
        import { total, cc } from './lib/b.js';
        import { fromCycle } from './lib/cyc.js';
        export function main() {}
        inc();
        console.log(def(), count, ns.count, total, cc, fromCycle(), typeof this, Object.keys(ns).join());
        try { count = 9; } catch (e) { console.log(e.name); }
        const m = await import('./dyn.js');
        console.log('dynamic', m.x, import.meta.url);
    )", "https://m.test/main.js", [&](Runtime::Result r) {
        finished = true;
        if (!r.ok) out += "failed: " + r.error + "\n";
    });
    rt.runJobs();
    EXPECT_TRUE(finished);
    EXPECT_EQ(out, "def 1 1 1 C function undefined count,default,inc\nTypeError\ndynamic 42 https://m.test/main.js\n");
    EXPECT_EQ(fetches, 5);   // each module once, however often it's imported

    std::string error;
    rt.evaluateModule("import { nope } from './lib/c.js';", "https://m.test/bad.js", [&](Runtime::Result r) { error = r.error; });
    rt.runJobs();
    EXPECT_EQ(error, "SyntaxError: https://m.test/lib/c.js doesn't export 'nope' (imported by https://m.test/bad.js)");
    rt.evaluateModule("import x from 'bare-name';", "https://m.test/bare.js", [&](Runtime::Result r) { error = r.error; });
    rt.runJobs();
    EXPECT_NE(error.find("can't resolve the module specifier 'bare-name'"), std::string::npos) << error;

    // An import map names it.
    ASSERT_TRUE(rt.import_map.add(R"({"imports": {"bare-name": "/lib/c.js", "lib/": "/lib/"}})", "https://m.test/"));
    EXPECT_EQ(rt.import_map.resolve("bare-name", "https://m.test/x.js"), "https://m.test/lib/c.js");
    EXPECT_EQ(rt.import_map.resolve("lib/a.js", "https://m.test/x.js"), "https://m.test/lib/a.js");
    EXPECT_EQ(rt.import_map.resolve("../up.js", "https://m.test/d/x.js"), "https://m.test/up.js");
    out.clear();
    rt.evaluateModule("import { cc } from 'bare-name'; console.log('mapped', cc);", "https://m.test/mapped.js");
    rt.runJobs();
    EXPECT_EQ(out, "mapped C\n");
    EXPECT_EQ(Runtime::resolveSpecifier("./a/../b.js?q#f", "https://h.test/x/y.js"), "https://h.test/x/b.js?q");
    EXPECT_EQ(moduleRequests("import a from './a.js'; export * from \"./b.js\"; import './a.js';"), (std::vector<std::string>{"./a.js", "./b.js"}));
}

TEST(Js, CoroutinesAndTheCollector) {
    Runtime rt;
    rt.setStepBudget(50'000'000);
    std::string out;
    rt.setConsole([&](std::string_view, const std::string& text) { out += text + "\n"; });
    // Values only a suspended frame holds: a member's base, call arguments, array
    // elements, a for-of iterator, a binary operand.
    ASSERT_TRUE(rt.evaluate(R"(
        var gates = [];
        const gate = () => new Promise(r => gates.push(r));
        (async () => {
            const a = ({id: 'base'})[await gate()];
            const b = ((x, y, z) => x.v + y + z.v)({v: 1}, await gate(), {v: 100});
            const c = [{n: 1}, await gate(), {n: 3}].map(o => o.n).join('');
            const o = {same: true};
            const d = o === await gate();
            let e = '';
            for (const v of [{k: 'p'}, {k: 'q'}]) { await gate(); e += v.k; }
            console.log(a, b, c, d, e);
        })();
        var it = (function* () { const keep = {deep: {deeper: 'kept'}}; yield 1; yield keep.deep.deeper; })();
        it.next();
        var dropped = (function* () { try { yield 1; } finally { console.log('WRONG: ran at collection'); } })();
        dropped.next();
        dropped = null;
        for (let i = 0; i < 100; i++) (async () => { const x = {i}; await new Promise(() => {}); return x; })();
    )").ok);
    const auto churn = [&] {
        ASSERT_TRUE(rt.evaluate("for (let i = 0; i < 20000; i++) ({a: [i], s: 'x' + i});").ok);
        rt.collectGarbage();
    };
    const size_t settled = rt.heapSize();
    churn();
    for (const char* v : {"'id'", "10", "({n: 2})", "undefined", "0", "0"}) {
        churn();
        const std::string resolve = std::string("gates.shift()(") + v + ")";
        ASSERT_TRUE(rt.evaluate(resolve).ok) << resolve;
        rt.runJobs();
    }
    churn();
    const Runtime::Result r = rt.evaluate("it.next().value");
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(utf8(r.value.asString()), "kept");
    EXPECT_EQ(out, "base 111 123 false pq\n");
    // The dropped generator and the forever-waiting async calls were collected.
    EXPECT_LT(rt.heapSize(), settled + 2000);
}

TEST(Js, WeakCollectionsAndMapIndex) {
    EXPECT_EQ(run("const wm = new WeakMap(); const k = {}; wm.set(k, 1); [wm.get(k), wm.has({}), wm.delete(k), wm.has(k)].join()"), "1,false,true,false");
    EXPECT_EQ(run("try { new WeakMap().set(1, 1) } catch (e) { e.name }"), "TypeError");
    EXPECT_EQ(run("const m = new Map(); for (let i = 0; i < 100000; i++) m.set('k' + i, i); for (let i = 0; i < 99990; i++) m.delete('k' + i); [m.size, m.get('k99999'), [...m.keys()].length].join()"), "10,99999,10");
    EXPECT_EQ(run("const s = new Set([0, -0, NaN, NaN, '1', 1]); [s.size, s.has(-0)].join()"), "4,true");
    Runtime rt;
    ASSERT_TRUE(rt.evaluate("var wm = new WeakMap(); var keep = {}; wm.set(keep, {v: 'kept'}); for (let i = 0; i < 1000; i++) wm.set({}, {big: i});"
                            "var chainA = {}; var chainB = {}; wm.set(chainA, chainB); wm.set(chainB, 'through a'); chainB = null;"
                            "var ref = new WeakRef({}); var held = new WeakRef(keep);").ok);
    const size_t before = rt.heapSize();
    rt.collectGarbage();
    EXPECT_LT(rt.heapSize(), before - 1500);
    const Runtime::Result r = rt.evaluate("[wm.get(keep).v, wm.get(wm.get(chainA)), ref.deref(), held.deref() === keep].join()");
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(utf8(r.value.asString()), "kept,through a,,true");
}

TEST(Js, EarlyErrors) {
    for (const char* bad : {"function* g() { var yield; }", "async function f() { var await; }", "function f(a, a) { 'use strict'; }",
                            "(a, a) => 1", "function f(a = 1) { 'use strict'; }", "a: a: ;", "break;", "while (1) { continue x; }",
                            "function f() { super.x; }", "new.target", "let x; var x;", "for (;;) function f() {}",
                            "function* g(x = yield) {}", "async function f(x = await 1) {}", "[...a, ] = []", "'use strict'; let = 1"}) {
        const std::string r = run(bad);
        EXPECT_EQ(r.rfind("throws: SyntaxError", 0), 0u) << bad << " → " << r;
    }
    for (const char* good : {"try {} catch { let t; } try { var t; } catch {}", "{ let r; } { var r; }", "function f(a) { var a; return a; } f(1)",
                             "var yield = 1; yield", "function f() { { function g() {} } let h; }", "a: { break a; }",
                             "x: for (;;) { for (;;) { continue x; } }", "class A { m() { return () => super.toString; } }", "(function () { new.target })"}) {
        const std::string r = run(good);
        EXPECT_NE(r.rfind("throws: SyntaxError", 0), 0u) << good << " → " << r;
    }
}

TEST(Js, CoroutineFuzz) {
    // Random mixes of generators, async functions, throws and returns: never a crash.
    std::mt19937 rng(62);
    const char* parts[] = {"yield 1;", "yield* [1, 2];", "await null;", "throw new Error('x');", "return 3;", "try { yield 2; } finally { await null; }",
                           "for (const v of g()) { if (v) break; }", "await Promise.reject(1).catch(() => 0);", "[await 1, yield 4];",
                           "f(); g().next();", "for await (const v of ag()) break;", "while (true) yield;"};
    for (int round = 0; round < 60; ++round) {
        std::string body;
        for (int i = 0; i < 6; ++i) body += parts[rng() % std::size(parts)];
        const std::string src = "async function* ag() { " + body + " }\nfunction* g() { yield 1; }\nasync function f() { try { const it = ag(); "
                                "for (let i = 0; i < 5; i++) await it.next(); await it.return(9); } catch (e) {} }\nf(); f();";
        Runtime rt;
        rt.setStepBudget(400'000);
        rt.evaluate(src);
        try {
            rt.runJobs();
        } catch (const Terminated&) {
        }
        rt.collectGarbage();
    }
}

TEST(Js, Date) {
    EXPECT_EQ(run("new Date(Date.UTC(2026, 10, 8, 4, 5, 6, 789)).toISOString()"), "2026-11-08T04:05:06.789Z");
    EXPECT_EQ(run("Date.parse('2026-11-08T04:05:06.789+09:00')"), "1794078306789");
    EXPECT_EQ(run("Date.parse('2026-11-08')"), "1794096000000");
    // With points, as toLocaleDateString('ko-KR') writes a day.
    EXPECT_EQ(run("['2026. 12. 29.', '2026.12.29 10:20', '12.29.2026', '2026/1/2'].map((s) => { const d = new Date(s); return [d.getFullYear(), d.getMonth() + 1, d.getDate(), d.getHours()].join('-'); }).join()"),
              "2026-12-29-0,2026-12-29-10,2026-12-29-0,2026-1-2-0");
    EXPECT_EQ(run("['2026.13.1', '2026/13/1', '2026.12.29T10:00', '1.2.3.4'].map((s) => isNaN(Date.parse(s))).join()"), "true,true,true,true");
    EXPECT_EQ(run("const d = new Date(1794110706789); Date.parse(d.toUTCString()) === 1794110706000 && Date.parse(String(d)) === 1794110706000"), "true");
    EXPECT_EQ(run("new Date(2024, 1, 29, 12).getDate() + ',' + new Date(2024, 0, 31).getMonth()"), "29,0");
    EXPECT_EQ(run("const e = new Date(2024, 1, 29); e.setFullYear(2025); [e.getMonth(), e.getDate()].join()"), "2,1");
    EXPECT_EQ(run("const h = new Date(0); h.setUTCHours(25, 61, 61, 1001); h.toISOString()"), "1970-01-02T02:02:02.001Z");
    EXPECT_EQ(run("[new Date('nope').getTime(), String(new Date(NaN)), new Date(8.64e15 + 1).getTime()].join()"), "NaN,Invalid Date,NaN");
    EXPECT_EQ(run("JSON.stringify({d: new Date(0)}) + typeof (new Date() + 1) + Object.prototype.toString.call(new Date())"), "{\"d\":\"1970-01-01T00:00:00.000Z\"}string[object Date]");
    EXPECT_EQ(run("[new Date('Nov 8, 2026 10:30 PM').getHours(), new Date('2026/11/08').getDate(), new Date(-62198755200000).toISOString()].join()"),
              "22,8,-000001-01-01T00:00:00.000Z");
}

TEST(Js, TypedArraysAndText) {
    EXPECT_EQ(run("const u = new Uint8Array([1, 2, 300, -1]); [u.join(), u.length, u[9], Object.prototype.toString.call(u)].join(' ')"), "1,2,44,255 4  [object Uint8Array]");
    EXPECT_EQ(run("new Uint8ClampedArray([1.5, 2.5, 300, -5, NaN]).join()"), "2,2,255,0,0");
    EXPECT_EQ(run("const b = new ArrayBuffer(8); const v = new DataView(b); v.setUint16(0, 0x1234); v.setFloat32(4, 1.5, true);"
                  "[new Uint8Array(b).join(), v.getUint16(0, true), new Int32Array(b, 4, 1)[0]].join(' ')"), "18,52,0,0,0,0,192,63 13330 1069547520");
    EXPECT_EQ(run("const m = new Int16Array([5, 1, 4]).map(x => x * 2).sort(); m.join() + (m instanceof Int16Array) + [...m.keys()]"), "2,8,10true0,1,2");
    EXPECT_EQ(run("const s = new Uint8Array(6); s.set([9, 8], 1); s.set(new Uint8Array([7]), 5); [s.join(), s.subarray(1, 3).join(), s.slice(-1).join()].join(' ')"),
              "0,9,8,0,0,7 9,8 7");
    EXPECT_EQ(run("const e = new TextEncoder().encode('h\\u00e9 \\u{1F600}'); e.length + ' ' + new TextDecoder().decode(e).length"), "8 5");
    EXPECT_EQ(run("new TextDecoder().decode(new Uint8Array([0x61, 0xff, 0x62]))"), "a\uFFFDb");
    EXPECT_EQ(run("const r = new ArrayBuffer(4, {maxByteLength: 16}); const t = new Uint8Array(r); r.resize(10); const m2 = r.transfer(); [t.length, r.detached, m2.byteLength].join()"),
              "0,true,10");
    EXPECT_EQ(run("try { new Uint8Array(-1) } catch (e) { e.name }"), "RangeError");
    EXPECT_EQ(run("const t = new Float64Array(2); t.x = 1; t[5] = 9; t['-0'] = 9; Object.keys(t).join() + ',' + t[5]"), "0,1,x,undefined");
}

TEST(Js, EvalAndFunction) {
    EXPECT_EQ(run("function f(a) { var local = 10; eval('var made = a + local; let inner = 5;'); return made + typeof inner; } f(2)"), "12undefined");
    EXPECT_EQ(run("[eval('1; 2 * 3'), (0, eval)('typeof f'), eval(42)].join()"), "6,undefined,42");
    EXPECT_EQ(run("function s() { 'use strict'; eval('var x = 1'); return typeof x; } s()"), "undefined");
    EXPECT_EQ(run("var g = 1; function h() { var g = 2; return (0, eval)('g'); } h()"), "1");
    EXPECT_EQ(run("new Function('a', 'b', 'return a + b')(2, 3)"), "5");
    EXPECT_EQ(run("try { new Function('a', '}); x = 1; ({') } catch (e) { e.name }"), "SyntaxError");
    EXPECT_EQ(run("try { eval('let = ;') } catch (e) { e.name }"), "SyntaxError");
    EXPECT_EQ(run("class A { m() { return eval('super.toString === Object.prototype.toString'); } } new A().m()"), "true");
    EXPECT_EQ(run("const G = Object.getPrototypeOf(function* () {}).constructor; new G('yield 7')().next().value"), "7");
    EXPECT_EQ(run("var n = 0; for (let i = 0; i < 1000; i++) eval('n += ' + (i % 3)); n"), "999");
}

TEST(Js, ProxyAndReflect) {
    EXPECT_EQ(run("const log = []; const p = new Proxy({a: 1}, {get(t, k, r) { log.push(String(k)); return k in t ? Reflect.get(t, k, r) : 'dflt'; },"
                  "set(t, k, v, r) { return Reflect.set(t, k, v * 2, r); }, has(t, k) { return k !== 'h' && k in t; }});"
                  "p.x = 5; [p.a, p.zz, p.x, 'a' in p, 'h' in p, log.join('')].join()"), "1,dflt,10,true,false,azzx");
    EXPECT_EQ(run("const p = new Proxy({}, {ownKeys() { return ['b', 'a']; }, getOwnPropertyDescriptor(t, k) { return {value: k, enumerable: true, configurable: true}; }});"
                  "Object.keys(p).join() + JSON.stringify({...p})"), "b,a{}");   // no get trap: the target has neither
    EXPECT_EQ(run("const f = new Proxy(function (a, b) { return a + b; }, {apply(t, th, args) { return t(...args) * 10; }, construct(t, args) { return {m: args[0]}; }});"
                  "[f(1, 2), new f(7).m, typeof f, Array.isArray(new Proxy([], {}))].join()"), "30,7,function,true");
    EXPECT_EQ(run("const {proxy, revoke} = Proxy.revocable({}, {}); revoke(); try { proxy.x } catch (e) { e.name }"), "TypeError");
    EXPECT_EQ(run("try { new Proxy(Object.freeze({k: 1}), {get() { return 2; }}).k } catch (e) { e.name }"), "TypeError");
    EXPECT_EQ(run("const o = Object.create(new Proxy({}, {get(t, k) { return k === 'q' ? 'via proto' : undefined; }})); o.q"), "via proto");
    EXPECT_EQ(run("class B { hi() { return 'hi ' + this.n; } } const i = new Proxy(new B(), {get(t, k, r) { return k === 'n' ? 'px' : Reflect.get(t, k, r); }});"
                  "i.hi() + (i instanceof B)"), "hi pxtrue");
    EXPECT_EQ(run("[Reflect.ownKeys({b: 1, 1: 2, [Symbol.iterator]: 0}).length, Reflect.defineProperty(Object.freeze({}), 'z', {value: 1}),"
                  "Reflect.getPrototypeOf([]) === Array.prototype, Reflect.construct(Date, [0]).getTime(), Reflect.apply(Math.max, null, [1, 3])].join()"),
              "3,false,true,0,3");
    EXPECT_EQ(run("const a = [0, 1]; Object.defineProperty(a, '1', {value: 1, configurable: false}); let threw = false; 'use strict';"
                  "try { Object.defineProperty(a, 'length', {value: 0}); } catch (e) { threw = true; } [threw, a.length].join()"), "true,2");
    EXPECT_EQ(run("const a = []; Object.defineProperty(a, '0', {value: 7}); const d = Object.getOwnPropertyDescriptor(a, '0'); [d.writable, d.enumerable, d.configurable, a[0]].join()"),
              "false,false,false,7");
    EXPECT_EQ(run("JSON.stringify(Object.groupBy([1, 2, 3, 4], x => x % 2 ? 'odd' : 'even')) + Map.groupBy([1, 2], x => x > 1).get(true)"),
              "{\"odd\":[1,3],\"even\":[2,4]}2");
}

TEST(Js, BigInt) {
    EXPECT_EQ(run("String(2n ** 100n) + ' ' + typeof 1n + ' ' + (12345678901234567890n * 3n) + ' ' + (-7n / 2n) + ' ' + (-7n % 2n)"),
              "1267650600228229401496703205376 bigint 37037036703703703670 -3 -1");
    EXPECT_EQ(run("[1n << 70n, -9n >> 1n, 7n & 3n, -1n | 4n, 5n ^ -2n, ~5n, 0xFEn, 1_000n, (255n).toString(16)].join()"),
              "1180591620717411303424,-5,3,-1,-5,-6,254,1000,ff");
    EXPECT_EQ(run("[1n == 1, 1n === 1, 2n > 1, 1n < 1.5, 10n > '9', 0n ? 1 : 0, BigInt('0x10'), BigInt(2 ** 60), Number(2n ** 64n)].join()"),
              "true,false,true,true,true,0,16,1152921504606846976,18446744073709552000");
    EXPECT_EQ(run("try { 1n + 1 } catch (e) { e.name }"), "TypeError");
    EXPECT_EQ(run("try { JSON.stringify(1n) } catch (e) { e.name }"), "TypeError");
    EXPECT_EQ(run("try { 1n / 0n } catch (e) { e.name }"), "RangeError");
    EXPECT_EQ(run("[BigInt.asIntN(8, 255n), BigInt.asUintN(8, -1n), BigInt.asIntN(64, 2n ** 63n)].join()"), "-1,255,-9223372036854775808");
    EXPECT_EQ(run("let i = 9n; i++; ++i; [i, new Map([[1n, 'm']]).get(1n), new Set([1n, 1n]).size].join()"), "11,m,1");
    EXPECT_EQ(run("const t = new BigInt64Array([1n, -2n, 2n ** 63n]); const d = new DataView(new ArrayBuffer(8)); d.setBigUint64(0, 0x0102030405060708n);"
                  "[t.join(), d.getUint8(0), d.getBigUint64(0, true).toString(16)].join(' ')"),
              "1,-2,-9223372036854775808 1 807060504030201");
    EXPECT_EQ(run("(+(false)) + ' ' + (!(true))"), "0 false");
}

// The scope and property storage behind the speed-ups: a call's scopes freed when it
// returns unless something can hold them, properties scanned or indexed, deletes as
// tombstones.
TEST(Js, ScopesAndPropertyStorage) {
    // A function that makes no closure gets its scopes freed; one that does keeps them.
    EXPECT_EQ(run("function leaf(a) { let b = a + 1; { let c = b * 2; return c; } }"
                  "function maker(a) { let b = a; return () => b++; }"
                  "const m = maker(5); let s = 0; for (let i = 0; i < 1000; i++) s += leaf(i); m(); [s, m(), m()].join()"),
              "1001000,6,7");
    // A direct eval can capture the scope too; an indirect one can't see it.
    EXPECT_EQ(run("function f(x) { return eval('() => x * 2'); } const g = f(21); g()"), "42");
    EXPECT_EQ(run("function f(x) { return (0, eval)('typeof x'); } f(1)"), "undefined");
    // Many properties: lookups past the scan limit, deletes, re-adds, and order kept.
    EXPECT_EQ(run("const o = {}; for (let i = 0; i < 100; i++) o['k' + i] = i;"
                  "for (let i = 0; i < 100; i += 2) delete o['k' + i];"
                  "o.k4 = 'again'; let sum = 0; for (const k in o) sum += typeof o[k] === 'number' ? o[k] : 0;"
                  "[Object.keys(o).length, Object.keys(o)[0], Object.keys(o).at(-1), sum, 'k2' in o, o.k99].join()"),
              "51,k1,k4,2500,false,99");
    // A small object: delete, then the same key back at the end.
    EXPECT_EQ(run("const o = {a: 1, b: 2, c: 3}; delete o.a; o.a = 4; delete o.b; JSON.stringify(o)"), "{\"c\":3,\"a\":4}");
    // Symbols and integer keys among many names.
    EXPECT_EQ(run("const s = Symbol('s'); const o = {[s]: 1}; for (let i = 0; i < 20; i++) o['p' + i] = i; o[2] = 'two'; o[1] = 'one';"
                  "delete o.p0; [Reflect.ownKeys(o).slice(0, 3).map(String).join('|'), o[s], Object.getOwnPropertySymbols(o).length].join()"),
              "1|2|p1,1,1");
    // for-in over a big object stays linear and visits each name once, own before inherited.
    EXPECT_EQ(run("const p = {z: 1, k3: 9}; const o = Object.create(p); for (let i = 0; i < 20000; i++) o['k' + i] = i;"
                  "let n = 0, z = 0; for (const k in o) { n++; if (k === 'z') z++; } [n, z].join()"),
              "20001,1");
}

// A prototype a page patches (a polyfill deleting a method and putting an accessor in its
// place): what it has after each delete, read through instances by code whose caches knew
// it before; past a few deletes as before; and order kept.
TEST(Js, DeleteKeepsShape) {
    EXPECT_EQ(run("function P() {} P.prototype.a = 1; P.prototype.b = 2; P.prototype.c = 3; P.prototype.d = 4;"
                  "const o = new P(); function read(x) { return [x.a, x.b, x.c, x.d].join('/'); }"
                  "const r = []; for (let i = 0; i < 300; i++) read(o); r.push(read(o));"
                  "delete P.prototype.b; r.push(read(o));"
                  "Object.defineProperty(P.prototype, 'b', {get() { return 'got'; }, configurable: true}); r.push(read(o));"
                  "delete P.prototype.a; for (let i = 0; i < 300; i++) read(o); r.push(read(o));"
                  "delete P.prototype.c; delete P.prototype.d; delete P.prototype.b; r.push(read(o));"
                  "P.prototype.a = 'back'; r.push(read(o), Object.keys(P.prototype).join(''));"
                  "r.join(' ')"),
              "1/2/3/4 1//3/4 1/got/3/4 /got/3/4 /// back/// a");
    // Own properties: values, flags and order after deletes, and as many again past the few.
    EXPECT_EQ(run("const o = {}; for (let i = 0; i < 10; i++) o['k' + i] = i; Object.defineProperty(o, 'k5', {value: 5, writable: false, enumerable: true, configurable: true});"
                  "function get(x, k) { return x[k]; } for (let i = 0; i < 200; i++) get(o, 'k7');"
                  "for (const k of ['k0', 'k3', 'k9', 'k1', 'k2', 'k8']) delete o[k];"
                  "o.k5 = 'no'; [Object.keys(o).join(), get(o, 'k7'), o.k5, 'k3' in o, Object.getOwnPropertyDescriptor(o, 'k5').writable].join(' ')"),
              "k4,k5,k6,k7 7 5 false false");
}

// Many classes' prototypes started alike (more than a shape may go ways on from there):
// each still gets and sets its methods and fields right, through instances, overridden
// and deleted; and length read first, of arrays and strings (and through others).
TEST(Js, ManyPrototypesAlike) {
    EXPECT_EQ(run("const cs = []; for (let i = 0; i < 300; i++) { function C() { this.v = i; } C.prototype.common = function () { return 'c'; };"
                  "  C.prototype['m' + i] = function () { return this.v; }; C.prototype.tail = i; cs.push(C); }"
                  "function call(o, i) { return o['m' + i]() + o.common() + o.tail; } let s = ''; for (let i = 0; i < 300; i += 37) s += call(new cs[i](), i) + ' ';"
                  "cs[74].prototype.common = function () { return 'x'; }; delete cs[111].prototype.tail; s += call(new cs[74](), 74) + ' ' + new cs[111]().tail;"
                  "s"),
              "0c0 37c37 74c74 111c111 148c148 185c185 222c222 259c259 296c296 74x74 undefined");
    EXPECT_EQ(run("function len(x) { return x.length; } let s = 0; for (let i = 0; i < 300; i++) s += len([1, 2, 3]) + len('ab') + len({length: 4}) + len(function (a, b) {});"
                  "const a = [1]; a.length = 5; [s, len(a), len(new String('xyz')), len(Object.create([1, 2]))].join()"),
              "3300,5,3,2");
}

// A set that meets objects of several shapes (signals' fields, each kind of node its own
// class): each written right, added where it's new, through setters and read-only ones
// as they say, the interpreter's and the machine code's.
TEST(Js, SetsOnSeveralShapes) {
    EXPECT_EQ(run("const kinds = [() => ({a: 1, v: 0}), () => ({b: 1, v: 0}), () => ({c: 1, d: 2, v: 0}), () => ({v: 0}), () => ({e: 1, f: 1, g: 1, v: 0}), () => ({h: 1, v: 0})];"
                  "function put(o, x) { o.v = x; o.w = x * 2; } const os = []; for (let i = 0; i < 600; i++) { const o = kinds[i % 6](); put(o, i); os.push(o); }"
                  "const ro = kinds[0](); Object.defineProperty(ro, 'v', {value: 'ro', writable: false}); put(ro, 7);"
                  "let seen = 0; const st = {set v(x) { seen = x; }}; put(st, 9); const fz = Object.freeze(kinds[1]()); put(fz, 3);"
                  "let s = 0; for (const o of os) s += o.v + o.w; [s, os[5].v, os[5].w, Object.keys(os[4]).join(''), ro.v, ro.w, seen, 'v' in st && !Object.getOwnPropertyDescriptor(st, 'w') ? 'acc' : 'own', fz.v, fz.w].join()"),
              "539100,5,10,efgvw,ro,14,9,own,0,");
}

// Engine safety found by test262 under a memory limit: iterators taken one value at a
// time and closed on failure, lengths checked before a result is built, accessors on
// array elements, and super with no prototype.
TEST(Js, IteratorsAndLimits) {
    // An endless iterator stops (and is closed) when the adder or mapFn throws.
    EXPECT_EQ(run("let closed = 0; const it = {[Symbol.iterator]() { return {next() { return {value: [1, 2], done: false}; }, return() { closed++; return {}; }}; }};"
                  "const set = Map.prototype.set; Map.prototype.set = function () { throw new Error('no'); };"
                  "let e1; try { new Map(it); } catch (e) { e1 = e.message; } Map.prototype.set = set;"
                  "let n = 0, e2; try { Array.from(it, () => { if (++n > 3) throw new Error('enough'); return n; }); } catch (e) { e2 = e.message; }"
                  "[e1, e2, closed, n].join()"),
              "no,enough,2,4");
    EXPECT_EQ(run("try { new Set(1); } catch (e) { e.name }"), "TypeError");
    // Array.from reads an array live, as its iterator does.
    EXPECT_EQ(run("const a = [1, 2, 3]; Array.from(a, (v, i) => { if (i === 0) a[2] = 30; return v; }).join()"), "1,2,30");
    // A length past 2^32 - 1 is a RangeError, not an allocation.
    EXPECT_EQ(run("const r = []; for (const f of [() => Array.prototype.map.call({length: Infinity}, x => x), () => Array.prototype.slice.call({length: 2 ** 40})])"
                  "  try { f(); r.push('no error'); } catch (e) { r.push(e.name); } r.join()"),
              "RangeError,RangeError");
    // An accessor on an existing element replaces the element.
    EXPECT_EQ(run("const a = ['foo', 'bar']; Object.defineProperty(a, 0, {get() { return 'got'; }}); [a[0], a.length, 'get' in Object.getOwnPropertyDescriptor(a, 0)].join()"),
              "got,2,true");
    EXPECT_EQ(run("try { Object.defineProperty([], 'length', {get() {}}); } catch (e) { e.name }"), "TypeError");
    // super.x where the home object has no prototype: a TypeError, after the right side.
    EXPECT_EQ(run("let n = 0; class C { static m() { super.x = n += 1; } } Object.setPrototypeOf(C, null);"
                  "let r; try { C.m(); } catch (e) { r = e.name; } [r, n].join()"),
              "TypeError,1");
}

// Collections while a script runs: at a loop's next round or a call's start, with the
// running stacks scanned and each call's arguments rooted. Here one runs every few
// hundred allocations, under everything that holds values mid-flight.
TEST(Js, CollectsWhileAScriptRuns) {
    Runtime rt;
    rt.setStepBudget(50'000'000);
    rt.setGcGrowth(300);
    const Runtime::Result r = rt.evaluate(
        // Closures kept and dropped, scopes a call frees itself, garbage per round.
        "const keep = []; let sum = 0;"
        "function leaf(a, b) { let t = {a, b}; return t.a + t.b; }"
        "for (let i = 0; i < 20000; i++) { const f = () => i; if (i % 1000 === 0) keep.push(f); sum += leaf(i, 1); [i, {i}]; }"
        // A generator suspended across collections, and one dropped half-way.
        "function* count() { let n = 0; while (true) yield {n: n++}; }"
        "const g = count(); for (let i = 0; i < 3000; i++) g.next(); count().next();"
        // A thrown object waiting while finally makes garbage; a WeakMap's live key.
        "let caught; try { try { throw {msg: 'kept'}; } finally { for (let i = 0; i < 2000; i++) ({i}); } } catch (e) { caught = e.msg; }"
        "const wk = {}; const wm = new WeakMap([[wk, 'v']]); for (let i = 0; i < 2000; i++) ({i});"
        // Arguments in a heap list while default parameters run and collect.
        "function late(a, b = (() => { for (let i = 0; i < 2000; i++) ({i}); return 2; })(), c) { return [a.x, b, c.y].join('/'); }"
        "const args = late.apply(null, [{x: 'ax'}, undefined, {y: 'cy'}]);"
        // A long forEach and a bound function.
        "let fe = 0; Array.from({length: 3000}, (_, i) => ({i})).forEach(o => { fe += o.i; ({o}); });"
        "const bound = function (p, q) { for (let i = 0; i < 2000; i++) ({i}); return p.v + q.v; }.bind(null, {v: 1});"
        "[keep.length, keep[7](), sum, g.next().value.n, caught, wm.get(wk), args, fe, bound({v: 2})].join()");
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(utf8(rt.toStringValue(r.value)), "20,7000,200010000,3000,kept,v,ax/2/cy,4498500,3");
    EXPECT_GT(rt.mid_script_collections, 50u);
    // What the loop made and dropped is gone already, not waiting for the script's end.
    EXPECT_LT(rt.heapSize(), 50'000u);
}

// A collection of a large heap has breaths in it, for a playing video's next picture; not one
// asked for all at once, as when the page goes.
// Nothing's to be made while a collection shows a video's picture; what is made all the same
// is kept, and what it holds, and no collection starts inside that one.
TEST(Js, MadeInACollection) {
    Runtime rt;
    rt.setGcGrowth(100'000'000);   // (none of its own accord)
    ASSERT_TRUE(rt.evaluate("globalThis.kept = []; for (let i = 0; i < 600000; ++i) kept.push({i});", "t").ok);
    rt.collectGarbage(true);
    const size_t before = rt.heapSize();
    size_t made = 0;
    rt.on_collecting = [&] {
        for (int i = 0; i < 50; ++i, made += 2) {
            Object* o = rt.newObject();
            rt.put(o, u"in", Value::object(rt.newObject()), kWritable);
        }
    };
    rt.collectGarbage(false);
    EXPECT_GE(made, 100u);
    EXPECT_EQ(rt.heapSize(), before + made);
    rt.on_collecting = nullptr;
    rt.collectGarbage(true);
    EXPECT_EQ(rt.heapSize(), before);
}

TEST(Js, ACollectionBreathes) {
    Runtime rt;
    int breaths = 0;
    rt.setGcGrowth(100'000'000);   // (none of its own accord)
    ASSERT_TRUE(rt.evaluate("globalThis.kept = []; for (let i = 0; i < 600000; ++i) kept.push({i});", "t").ok);
    rt.on_collecting = [&] { ++breaths; };
    rt.collectGarbage(true);
    EXPECT_EQ(breaths, 0);
    rt.collectGarbage(false);
    EXPECT_GE(breaths, 1);
    const Runtime::Result r = rt.evaluate("kept.length + kept[599999].i", "t");
    ASSERT_TRUE(r.ok);
    EXPECT_EQ(utf8(rt.toStringValue(r.value)), "1199999");
}

// What a click starts isn't stopped by a collection soon due: it comes half as late again,
// once, however many clicks, and the one after it as ever.
TEST(Js, ACollectionIsPutOffOnce) {
    const auto made = [](int puts) {   // how many objects are made before a collection stops the script
        Runtime rt;
        rt.setGcGrowth(20'000);
        for (int i = 0; i < puts; ++i) rt.putOffGc();
        int n = 0;
        while (rt.mid_script_collections == 0 && n < 200) {
            (void)rt.evaluate("for (let i = 0; i < 1000; ++i) ({});", "t");
            ++n;
        }
        return n;
    };
    const int usual = made(0), once = made(1);
    EXPECT_GT(once, usual + usual / 4);
    EXPECT_LT(once, usual * 2);
    EXPECT_EQ(made(5), once);
}

TEST(Js, DivisionAfterPostfixIncrement) {
    EXPECT_EQ(run("var d = 10, k = [1, 2, 3, 4]; var y = d++ / 2; var z = k[d-- / 5 >> 1]; y + ',' + z + ',' + d"), "5,2,10");
}

TEST(Js, RegexAfterAStatementHead) {
    EXPECT_EQ(run("var a = [], s = ['and[1]', 'x', 'not[2]'];"
                  "for (let t of s) /and\\[\\d+\\]/.test(t) ? a.push('a') : /not\\[\\d+\\]/.test(t) && a.push('n');"
                  "if (true) /x/.test('x') && a.push('i');"
                  "var i = 0; while (i++ < 1) /y/.test('y') && a.push('w');"
                  "var b = (4) / 2;"
                  "a.join('') + b"), "aniw2");
}

TEST(Js, ATaggedTemplateSiteGivesTheSameStringsEachTime) {
    // lit tells templates apart by this identity, and rebuilds the DOM when it differs.
    EXPECT_EQ(run("function tag(s) { return s; }"
                  "function f(x) { return tag`a${x}b`; }"
                  "const a = f(1), b = f(2), g = () => tag`q`;"
                  "[a === b, a.raw === b.raw, g() === g(), tag`q` === g(), a.join()].join()"),
              "true,true,true,false,a,b");
}

TEST(Js, NativesCalledInsideAConstructorAreCalls) {
    // A Promise executor runs while Promise's constructor does: String() there is still a call.
    EXPECT_EQ(run("let t; new Promise(() => { t = typeof String(1) + typeof Number('2') + typeof Boolean(0); }); "
                  "const m = new Map([[1, typeof String(3)]]); t + m.get(1)"),
              "stringnumberbooleanstring");
}

TEST(Js, ArgumentsCallee) {
    EXPECT_EQ(run("function f() { return arguments.callee; } "
                  "function g() { 'use strict'; try { return arguments.callee; } catch (e) { return e instanceof TypeError; } } "
                  "const keys = (function () { return Object.keys(arguments).join(); })(1, 2); "
                  "[f() === f, g(), keys].join()"),
              "true,true,0,1");
}

TEST(Js, WithStatement) {
    EXPECT_EQ(run("var o = { a: 1, f() { return this === o; } }, a = 'outer', b = 2; var out = [];"
                  "with (o) { out.push(a, b, f(), typeof a); a = 5; b = 3; }"
                  "out.push(o.a, b, a);"
                  "var u = { x: 1, [Symbol.unscopables]: { x: true } }, x = 'mine';"
                  "with (u) out.push(x);"
                  "out.join()"),
              "1,2,true,number,5,3,outer,mine");
    EXPECT_EQ(run("'use strict'; with ({}) {}"), "throws: SyntaxError: with isn't allowed in strict mode (line 1)");
}

TEST(Js, ARegexMayFollowAStatementsClosingBrace) {
    // Minified code: function f(){...}/^loade|c/.test(document.readyState) (Twitter's
    // widgets.js, Tistory). After an expression's } it still divides.
    EXPECT_EQ(run("var out = []; function f(){}/a/.test('a') && out.push(1); {}/b/g.test('b') && out.push(2);"
                  "class C{}/c/.test('c') && out.push(3); switch (1) {}/d/.test('d') && out.push(4);"
                  "var h = function(){ return 3 }/2; out.push(typeof h, ({}).x/1);"
                  "out.join()"),
              "1,2,3,4,number,NaN");
}

TEST(Js, DeleteThroughAShortCircuitedChain) {
    // delete a?.b.c with a nullish: true, nothing deleted (it used to escape the engine).
    EXPECT_EQ(run("var a = null, o = { b: { c: 1 } }; [delete a?.b.c, delete o?.b.c, 'c' in o.b, delete a?.b].join()"), "true,true,false,true");
}

TEST(Js, StringsGrowInPlaceAndEvalKeepsItsValue) {
    // s += x on a string nothing else holds appends where it is (it was a copy each time:
    // quadratic). What the right side does to s first still counts.
    EXPECT_EQ(run("function f() { let s = ''; for (let i = 0; i < 1000; i++) s += 'ab'; let t = s; s += 'c'; return [s.length, t.length].join(); } f()"), "2001,2000");
    EXPECT_EQ(run("var x = 'a'; x += (x = 'q', 'b'); x"), "ab");
    EXPECT_EQ(run("eval(\"var y = 'a'; y += 'b'\")"), "ab");
    EXPECT_EQ(run("var z = 'p'; var w = z; z += z; [z, w].join()"), "pp,p");
}

TEST(Js, ErrorStacksListTheCalls) {
    EXPECT_EQ(run("function inner() { return new Error('x').stack; } function outer() { return inner(); }"
                  "var s = outer(); [s.split('\\n').length, /at inner \\(/.test(s), /at outer \\(/.test(s)].join()"), "4,true,true");
}

TEST(Js, FunctionArgumentsWhileItRuns) {
    EXPECT_EQ(run(R"(
        function f(a, b) { return f.arguments.length + ':' + f.arguments[1]; }
        function g() { return g.arguments === null; }
        f(1, 'x', 3) + ' ' + (f.arguments === null) + ' ' + g();
    )"), "3:x true false");
}

TEST(Js, FastPathsKeepTheirSemantics) {
    // Top-level vars (the global object's) append in place too; a second holder keeps its copy.
    EXPECT_EQ(run("var h = ''; for (var i = 0; i < 500; i++) h += 'ab'; var c = h; h += 'x'; [h.length, c.length, h.slice(-2)].join()"), "1001,1000,bx");
    // ++ and -- on a number found where it was last time; on a const, still an error.
    EXPECT_EQ(run("function f() { var n = 0, m = 10; for (var i = 0; i < 5; i++) { n++; --m; } return [n, m, i].join(); } f()"), "5,5,5");
    EXPECT_EQ(run("function f() { const k = 1; try { k++; } catch (e) { return e.name; } } f()"), "TypeError");
    // An array element's compound assignment in place; the right side may shrink the array.
    EXPECT_EQ(run("var a = [1, 2, 3]; a[1] += 10; a[0] |= 8; var b = [1, 2]; b[1] += (b.length = 1, 5); [a.join(), b.length, b[1]].join(';')"), "9,12,3;2;7");
    // A frozen array's elements stay as they were.
    EXPECT_EQ(run("var f = Object.freeze([1, 2]); f[0] = 9; f[1] += 5; f.join()"), "1,2");
    EXPECT_EQ(run("'use strict'; var g = Object.freeze([1]); var r; try { g[0] = 2; } catch (e) { r = e.name; } r"), "TypeError");
}

TEST(Js, LongParenthesizedGroupsParseOnce) {
    // Groups past the arrow look-ahead's first 256 tokens, nested: each was tried as arrow
    // parameters, and the ones inside again for each try (exponential: a hang).
    std::string g = "0";
    for (int d = 0; d < 25; ++d) {
        std::string group = "(x=1,";
        for (int i = 0; i < 140; ++i) group += "y=2,";
        g = group + "z=" + g + ")";
    }
    EXPECT_EQ(run("var x, y, z; var r = " + g + "; r"), "0");
    // Arrows still found inside and after such groups.
    std::string arrows = "var f = (a = (";
    for (int i = 0; i < 300; ++i) arrows += "1,";
    arrows += "2), b = (c, d) => c + d) => a + b(3, 4); f()";
    EXPECT_EQ(run(arrows), "9");
    EXPECT_EQ(run("var k = ((p) => (q) => p * q)(6)(7); k"), "42");
}

TEST(Js, RegExpsWithARequiredLiteralFailFastAndStillMatch) {
    // No "@" or "%40" anywhere: no match, without backtracking through every start.
    EXPECT_EQ(run("var s = 'x'.repeat(20000) + ' ' + 'y'.repeat(5000); /\\S+(@|%40)\\S+\\.\\S+/.test(s)"), "false");
    EXPECT_EQ(run("[/\\S+(@|%40)\\S+\\.\\S+/.test('mail: a@b.com'), /\\S+(@|%40)\\S+\\.\\S+/.test('a%40b.org'), /AB(c|d)/i.test('abD'),"
                  " 'xoaob zob'.replace(/o(a|b)/g, '#')].join()"), "true,true,true,x## z#");
}

// Parsed ahead, on other threads: run as if not, once each, and only for the very source.
TEST(Js, ParsedAheadRunsTheSame) {
    const std::string pad = "/*" + std::string(5000, 'x') + "*/";
    const std::string one = pad + "var a = 'one'; function f(n) { return n < 2 ? 1 : n * f(n - 1) } f(5) + a";
    const std::string two = pad + "var a = 'two'; function f(n) { return n < 2 ? 1 : n * f(n - 1) } f(5) + a";
    const std::string bad = pad + "var = ;";
    const std::string mod = pad + "import x from './x.js'; export default 1";
    std::vector<std::thread> threads;
    for (const std::string* s : {&one, &two, &bad, &one}) threads.emplace_back([s] { parseAhead(*s, false); });
    threads.emplace_back([&] { parseAhead(mod, true); });
    for (std::thread& t : threads) t.join();
    EXPECT_EQ(moduleRequests(mod), (std::vector<std::string>{"./x.js"}));
    EXPECT_EQ(moduleRequests(mod), (std::vector<std::string>{"./x.js"}));
    for (int again = 0; again < 2; ++again) {
        Runtime rt;
        auto r = rt.evaluate(one, "one");
        ASSERT_TRUE(r.ok);
        EXPECT_EQ(utf8(*rt.toString(r.value)), "120one");
        r = rt.evaluate(two, "two");
        ASSERT_TRUE(r.ok);
        EXPECT_EQ(utf8(*rt.toString(r.value)), "120two");
        EXPECT_FALSE(rt.evaluate(bad, "bad").ok);
    }
    forgetParsed();
}

// The longer functions called where they're written are compiled on the thread that read them:
// one inside another, with parameters that are patterns, text from it, and what can't be compiled.
TEST(Js, CompiledAheadRunsTheSame) {
    const std::string pad = "/*" + std::string(1100, 'x') + "*/";
    const std::string nested = "var seen = [], outside = 'o'; (function (a, { b, c = 3 }) {" + pad +
        " var r = (function (d, [e]) {" + pad + " class K { static s = d; m(x = e) { return x + outside } } seen.push(new K().m(), K.s, /a+/.exec('caat')[0], `t${d}t`, arguments.length);"
        " return (() => {" + pad + " return [a, b, c, d, e].join('') })() })(4, [5]); seen.push(r);"
        " for (let i = 0; i < 3; i++) seen.push((() => i)()); try { throw { q: a } } catch ({ q }) { seen.push(q) } finally { seen.push('f') }"
        " })(1, { b: 2 }); (function () {" + pad + " seen.push(eval('1+1')) })(); var text = (function f(z) {" + pad + " return f.toString().length + f.name + f.length })(0);"
        " !function* () {" + pad + " yield 1 }(); (async function () {" + pad + " await 0; seen.push('late') })(); seen.join() + text";
    std::string deep_ = "(function () {" + pad + " return ";
    for (int i = 0; i < 380; ++i) deep_ += "[";
    deep_ += "1";
    for (int i = 0; i < 380; ++i) deep_ += "]";
    deep_ += ".length })() + '" + std::string(4096, 'd') + "'.length";
    std::string deeper_ = "(function () {" + pad + " return ";   // (more than is compiled: run as it stands)
    for (int i = 0; i < 600; ++i) deeper_ += "!";
    deeper_ += "1 })() + '" + std::string(4096, 'd') + "'";
    deeper_ += ".length";
    const std::string deep = deep_, deeper = deeper_;
    std::vector<std::string> plain;
    for (const std::string* s : {&nested, &deep, &deeper}) {
        Runtime rt;
        const auto r = rt.evaluate(*s, "t");
        ASSERT_TRUE(r.ok) << r.error;
        plain.push_back(utf8(*rt.toString(r.value)));
    }
    EXPECT_EQ(plain[0].substr(0, plain[0].find("f,2")), "5o,4,aa,t4t,2,12345,0,1,2,1,");
    forgetParsed();
    for (int round = 0; round < 3; ++round) {
        std::vector<std::thread> threads;
        for (const std::string* s : {&nested, &deep, &deeper, &nested}) threads.emplace_back([s] { parseAhead(*s, false); });
        for (std::thread& t : threads) t.join();   // (ended, and whatever was theirs with them)
        size_t at = 0;
        for (const std::string* s : {&nested, &deep, &deeper}) {
            Runtime rt;
            const auto r = rt.evaluate(*s, "t");
            ASSERT_TRUE(r.ok) << r.error;
            EXPECT_EQ(utf8(*rt.toString(r.value)), plain[at++]);
            rt.collectGarbage();
        }
    }
    forgetParsed();
}

// A long script's functions are read by helpers first, on threads of their own: it's as if they
// weren't, for functions that only look like ones, or are others by what's around them, too.
TEST(Js, ReadAlongsideRunsTheSame) {
    std::string code = "var out = [], o = {}, late = [];\n";
    for (int i = 0; code.size() < (600u << 10); ++i) {
        const std::string n = std::to_string(i);
        code += "o.f" + n + "=function(a,b){var c=a+" + n + ";\nreturn function(d){return c+d+b.length+arguments.length}};\n";
        code += "function g" + n + "(x){function h(y){return y*2}return h(x)+(z=>z+x)(1)}";
        if (i % 40) continue;
        code += "out.push(o.f" + n + "(1,'ab')(2),g" + n + "(" + n + "),o.f" + n + ".toString().length);\n";
        // (In a string, a template, a regular expression and a comment: none is one.)
        code += "out.push('x=function(){return 1}',`q=function(a){${function(z){return z+1}(2)}}`,/=function(a){}/.test('=functiona'),(function(a/*=function(*/,b){return a+b})(1,2));\n";
        code += "out.push((function(){'use strict';var t=function(){return this===undefined};return t()})(),(function(){return function(){return this===undefined}})()());\n";
        code += "late.push(async function(w){return await(w)},async\tfunction(w){await null;return await (w)});out.push([...(function*(){var k=function(yield_){return yield_};yield(k(1));yield 2})()].join('-'));\n";
        code += "class A" + n + "{#p=" + n + ";constructor(){this.k=function(){return new.target===undefined}}m(){var self=this,q=function(){return self.#p};return q()+this.k()}};out.push(new A" + n + "().m());\n";
        code += "for(var i" + n + "=(function(a){return'p'in a})({p:1}),j" + n + "=0;j" + n + "<1;j" + n + "++)out.push(i" + n + ");\n";
        code += "try{(function(){\n\nnull.x})()}catch(e){out.push(String(e.stack).replace(/^[^\\n]*/,'').match(/\\d+/)[0])}";
        code += "out.push((function(v){return function(){return eval('v')}})(" + n + ")());\n";
    }
    code += "late.forEach((f,i)=>f(i).then(v=>out.push('l'+v)));";
    for (const bool strict : {false, true}) {
        const std::string all = (strict ? "\"use strict\";" : "") + code;
        std::string got[2];
        for (const bool ahead : {false, true}) {
            forgetParsed();
            if (ahead) std::thread([&] { parseAhead(all, false); }).join();
            Runtime rt;
            auto r = rt.evaluate(all, "t");
            ASSERT_TRUE(r.ok) << r.error;
            r = rt.evaluate("out.join()", "u");
            ASSERT_TRUE(r.ok);
            got[ahead] = utf8(*rt.toString(r.value));
        }
        EXPECT_GT(got[0].size(), 1000u);
        EXPECT_EQ(got[0], got[1]);
        // A mistake far into it: the same one, at the same place.
        const std::string bad = all + "\nvar z = function(y){ let y = 1 };";
        std::string errors[2];
        for (const bool ahead : {false, true}) {
            forgetParsed();
            if (ahead) std::thread([&] { parseAhead(bad, false); }).join();
            Runtime rt;
            const auto r = rt.evaluate(bad, "t");
            EXPECT_FALSE(r.ok);
            errors[ahead] = r.error;
        }
        EXPECT_EQ(errors[0], errors[1]);
    }
    forgetParsed();
}

// arguments made only when they're needed; functions' own properties likewise.
TEST(Js, ArgumentsAndFunctionsPropertiesPutOff) {
    Runtime rt;
    const auto is = [&](const std::string& code, const std::string& want) {
        auto r = rt.evaluate(code, "t");
        ASSERT_TRUE(r.ok) << code << ": " << r.error;
        EXPECT_EQ(utf8(*rt.toString(r.value)), want) << code;
    };
    is("(function(a) { var n = arguments.length, t = []; for (var i = 0; i < n; i++) t.push(arguments[i]); return t.join() })(1, 2, 3)", "1,2,3");
    is("(function() { return typeof arguments[5] + typeof arguments[-1] + typeof arguments['x'] + arguments[0.5] + arguments['1'] })(1, 2)", "undefinedundefinedundefinedundefined2");
    is("(function() { var x = arguments[0]; arguments[0] = 9; return x + arguments[0] + arguments.length })(1)", "11");
    is("(function() { arguments.length = 7; return arguments.length })(1)", "7");
    is("(function(a) { a = 5; return arguments[0] })(1)", "5");
    is("(function() { return (function() { return arguments.length + [].slice.call(arguments).join() }).apply(null, arguments) })(4, 5)", "24,5");
    is("(function() { return (() => arguments[1])() })(4, 5)", "5");
    is("(function() { try { throw 1 } catch (e) { return arguments[0] + arguments.length } })(8)", "9");
    is("(function() { return arguments[Symbol.iterator] === [].values && [...arguments].length })(8, 9)", "2");
    is("(function() { return arguments.callee.name })()", "");
    is("(function f() { return arguments[0] ? arguments[0] + f(arguments[0] - 1) : 0 })(4)", "10");
    is("(function() { var k = { toString() { return '0' } }; return arguments[k] })(6)", "6");
    is("(function() { arguments = 3; return arguments })(6)", "3");
    is("(function() { if (arguments.length > 1) { var arguments; } return arguments[0] })(6)", "6");
    is("(function*() { yield arguments[0]; yield arguments.length })(6, 7).next().value", "6");
    is("function F(a, b) {} var p = F.prototype; '' + (p.constructor === F) + F.length + F.name + Object.getOwnPropertyNames(F)", "true2Flength,name,arguments,caller,prototype");
    is("function G() {} G.x = 1; '' + Object.keys(G) + Object.getOwnPropertyNames(G).length + delete G.name + ('name' in G) + G.hasOwnProperty('name')", "x6truetruefalse");
    is("function H() {} '' + (new H() instanceof H) + (Object.getPrototypeOf(new H()) === H.prototype)", "truetrue");
    is("var A = (x, y) => x; '' + A.length + A.name + ('prototype' in A) + typeof A.call", "2Afalsefunction");
    is("function *K() {} '' + typeof K.prototype + (K.prototype.constructor === Object) + Object.keys(K.prototype).length", "objectfalse0");
    is("class C { m() {} static s() {} } '' + C.prototype.m.name + C.s.length + typeof C.prototype.m.prototype", "m0undefined");
    is("var fs = []; for (let i = 0; i < 2000; i++) fs.push(function() { return i }); fs[7].prototype.q = 1; '' + fs[7].prototype.q + fs[8].prototype.q + fs[9]()", "1undefined9");
}

TEST(Js, DefinePropertiesTakesSymbols) {
    Runtime rt;
    auto r = rt.evaluate("var S = Symbol('s'), o = {a: 1, [S]: 2}; var t = Object.defineProperties({}, Object.getOwnPropertyDescriptors(o));"
                         "var c = Object.create({}, {[S]: {value: 7}, b: {value: 1, enumerable: true}}); var n = {}; Object.defineProperty(n, S, {value: {value: 3}, enumerable: false});"
                         "'' + t[S] + Object.keys(t) + c[S] + Object.keys(c) + Object.getOwnPropertySymbols(Object.defineProperties({}, n)).length", "t");
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(utf8(*rt.toString(r.value)), "2a7b0");
}

// Every kind of mixture, against what Python's unicodedata makes of it; and the usual line that takes accents off.
TEST(Js, NormalizeAllForms) {
    Runtime rt;
    const std::string samples =
        "const S=['\\uD838\\uDC05\\uD835\\uDE5D\\u0323\\uFD9A\\uFB55\\u0065\\u1D53\\uFB71\\uAC00\\uFF50\\uD835\\uDFAC\\u2CF1\\uD83B\\uDE68\\uD83B\\uDE2D','\\u0065"
        "\\uFA6D\\u00C0\\u0061\\u1F79\\u0065\\u0045\\u1EDF\\uD835\\uDDF5\\u1E4E\\u0323\\u33AA\\u32F5\\u1B06','\\u319B\\uD803\\uDF84\\uD801\\uDF9E\\u322E\\u32C6\\uAC"
        "00\\u1E67\\uD835\\uDED3\\u2209\\u0061\\u0045\\u0061\\uF98C\\uFF76','\\uAC00\\u1E48\\u1ECB\\u2126\\uAC00\\u32C1\\u0045\\u0061\\uD83C\\uDD3C\\u0308\\uF9FF\\"
        "u0061\\uFCF9\\u1B73','\\uD835\\uDEC2\\u305C\\u2FB6\\u073C\\uD835\\uDF5A\\uFC0B\\u035E\\uD803\\uDD26\\uF922\\uD835\\uDFFB\\uD87E\\uDD18\\uD835\\uDD10\\u040"
        "3\\u0323','\\uFC5B\\u1F2C\\uD835\\uDFB0\\u11CC\\uD83C\\uDE2F\\u1DE4\\u1CD1\\uF99A\\uFAB3\\u0301\\u0301\\uFC2E\\u30D6\\u2F3A','\\u1B3B\\uD87E\\uDCF5\\u0065"
        "\\uFC8A\\u0065\\u24B9\\uFE79\\u0045\\uD87E\\uDC18\\u0323\\u0231\\u0045\\uD835\\uDDA7\\uFC1A','\\uD835\\uDE60\\u0045\\uFF87\\uAC00\\u215B\\u24C5\\uD87E\\uD"
        "CC9\\uD835\\uDDD3\\u0045\\u3275\\u0308\\uD87E\\uDD9F\\uD835\\uDE4B\\u330F','\\u0301\\u1DCF\\u32FC\\uAC00\\u0741\\u0323\\uD834\\uDD80\\u0301\\uF99C\\uFEA2"
        "\\u0323\\u01F0\\uFFB7\\uD835\\uDD07','\\uD83B\\uDE10\\uD835\\uDC5E\\uAC00\\u0065\\u11D2\\u1E4D\\uFE7A\\uFB52\\uD835\\uDD78\\uFFE1\\uD835\\uDF40\\u0061\\u2A"
        "74\\u0308','\\uD87E\\uDD41\\u02DA\\u2F8E\\uFE5A\\uFF89\\u32A7\\uAC00\\uFEFA\\u3339\\u1D53\\uFEFA\\u1EE1\\u0301\\uD87E\\uDCEE','\\u0061\\u3168\\uD834\\uDD6"
        "8\\u3164\\uFF01\\uF9F5\\uAC00\\uD835\\uDEF1\\uD87E\\uDE02\\u0301\\uD835\\uDFFF\\uAC00\\u016C\\u2FC0','\\u2F14\\u01CD\\uD835\\uDC11\\u0065\\uD83C\\uDD42\\u"
        "33F5\\uFDAE\\u210A\\u0308\\uFC3F\\u1D41\\u0045\\uD805\\uDC42\\u0301','\\uD804\\uDC9C\\u0061\\u1195\\uFDB6\\u0301\\uFD98\\u3298\\uD838\\uDC24\\u0065\\u2169"
        "\\uD835\\uDE36\\u0323\\u013A\\uD87E\\uDC7E','\\uFF5E\\uD835\\uDC69\\uD87E\\uDD92\\u33F1\\uD835\\uDF4E\\u2F66\\uD83B\\uDE0A\\uD87E\\uDD69\\uD83C\\uDD2B\\u2"
        "F13\\uFB8D\\u0065\\uD835\\uDE84\\uFC7D','\\u0301\\uFFB2\\u035E\\u1FFA\\u08CA\\u0323\\u0045\\u0061\\u0323\\u117F\\u0065\\uD87E\\uDD08\\u0323\\u0045','\\uAC"
        "00\\uD806\\uDD43\\uD87E\\uDC51\\uD835\\uDC17\\uFEB5\\u3389\\u0045\\uFF5B\\uA8ED\\u0065\\u08FF\\uD802\\uDEE5\\u32B6\\u0045','\\u0065\\u1CE2\\uD835\\uDDF6\\"
        "uFEB0\\u1FA5\\uFE96\\uD87E\\uDD4B\\u0301\\u0308\\u3347\\u33D8\\uD835\\uDF1A\\u3254\\uD835\\uDDA4','\\u118B\\uFAB6\\uFB38\\u3152\\uFD9F\\uD835\\uDF7A\\uD87"
        "E\\uDDCB\\uF9E2\\u1FBA\\u0061\\u0323\\u1F54\\uD835\\uDC2B\\uD87E\\uDD66','\\u3207\\u0323\\u33BF\\uD835\\uDF67\\u0323\\uD835\\uDC61\\uD87E\\uDDE7\\u02DC\\u"
        "FF4B\\u1E44\\u0BCB\\u1E74\\u0313\\uFBF4','\\u328E\\uFB7A\\uD834\\uDE44\\u0045\\u0DDC\\uD835\\uDD26\\u3364\\u0308\\u0065\\u1114\\u1DA9\\u0323\\uFBFC\\u0045"
        "','\\u0045\\u04D3\\uD835\\uDDD4\\uD87E\\uDDD0\\u0061\\u0045\\uD835\\uDDDA\\u1DB7\\uD835\\uDF26\\u1FFE\\uD834\\uDD89\\uD835\\uDEE4\\u3052\\u32F8','\\uD835"
        "\\uDFB6\\uAC00\\u20DA\\u1F3A\\u0323\\uD835\\uDF85\\u0061\\uFAB2\\uAC00\\u0228\\uD87E\\uDD71\\u329A\\u0323\\uD87E\\uDC5A','\\uFB83\\u210A\\uFC7A\\u04E3\\uD8"
        "7E\\uDD52\\u2FB4\\u0304\\u0065\\uFCD6\\u1E82\\u089A\\u0308\\uFE3C\\u0065','\\uD87E\\uDE11\\u0301\\uFE29\\uF9AF\\u3374\\u11CC\\u0308\\uFA91\\u0065\\u11FD\\"
        "u08DE\\u0045\\u0045\\uFDF9','\\u2116\\uD87E\\uDC36\\uFF69\\u24D6\\uD835\\uDEB2\\uD835\\uDECA\\u2F11\\u0061\\uD83B\\uDE8D\\uD838\\uDC65\\u0061\\u0323\\u006"
        "5\\uFA57','\\uD835\\uDE45\\u0162\\u0323\\u0FA2\\uAC00\\u3141\\u1DE9\\uFC7D\\u2F0C\\uFE40\\u0301\\u1171\\u11B6\\uAC00','\\u0301\\uFD82\\u32FF\\u32DD\\uFFA6"
        "\\u1DB6\\u0061\\uD804\\uDEEA\\uD835\\uDEFA\\uD83B\\uDE59\\u0308\\u3208\\u1FE9\\uFA09','\\u035D\\u0065\\uFC49\\u0F5C\\uD87E\\uDDDE\\u0390\\u00B8\\uFF69\\uD"
        "835\\uDED6\\uAC00\\u1EF3\\u1EF1\\uFD11\\uD838\\uDC5B','\\u0045\\u213D\\u0323\\u0308\\uFC61\\u1AB8\\u2096\\u0305\\uA8E1\\uD835\\uDF3E\\u1EE2\\u0308\\uD835"
        "\\uDE1F\\uFDB8','\\uD87E\\uDC43\\uD835\\uDE4E\\uFCF0\\uD835\\uDC0B\\u33DA\\uD835\\uDDF6\\u3056\\uFC99\\uD835\\uDEC8\\uFA97\\u0308\\uD835\\uDE70\\u04ED\\uD8"
        "7E\\uDC35','\\uD801\\uDF8A\\uD83B\\uDE91\\u2F01\\u01ED\\u32CA\\uD83B\\uDE15\\uAC00\\u0139\\uD835\\uDF31\\u0305\\u0323\\u0045\\u0323\\u0323','\\uFEEA\\uFD1"
        "8\\u116C\\uD83C\\uDE1C\\u33FD\\u0323\\u1E31\\u0301\\u0323\\u33C6\\uD87E\\uDDA1\\uFEA4\\u335E\\u0DDE','\\u2FB1\\u0308\\u1DD9\\uF95C\\u0065\\uFF2F\\uD87E\\u"
        "DD38\\uFE60\\uAC00\\uFC06\\u2111\\u2DE7\\u3192\\u0209','\\u2F60\\uD804\\uDC70\\uFA06\\uD801\\uDF92\\uD83C\\uDE25\\uD835\\uDF9A\\uFC12\\uFD2E\\u0045\\uFB68"
        "\\u1FEF\\u0301\\uAC00\\u0061','\\u1D52\\u321B\\uD834\\uDD70\\u0301\\u0323\\uD83B\\uDE8E\\u0323\\u0301\\u0323\\u0308\\u0F37\\u0065\\u3362\\uD835\\uDE0B','"
        "\\u0308\\uF90C\\uAC00\\u114F\\u0045\\u00CD\\u325C\\u0061\\uD835\\uDF5B\\u0061\\uFBE4\\u0308\\u0045\\u2F36','\\u0323\\uD83C\\uDE37\\u1111\\u3226\\u0061\\u03"
        "6D\\u2092\\uD835\\uDF51\\u24AF\\u0301\\u1E3F\\u33C3\\u0065\\u32C9','\\u082D\\uD83B\\uDE6A\\uD87E\\uDC97\\u215C\\u33A7\\u0061\\u1F94\\uD87E\\uDC5D\\uFB88\\"
        "u2C7D\\uD87E\\uDD81\\uFCD0\\u1D9C\\uD83C\\uDD26','\\uD801\\uDF8A\\u0323\\uD835\\uDC86\\u1F7A\\uD83B\\uDE8E\\u0308\\u0308\\u3383\\uD87E\\uDCC0\\u0045\\uD83"
        "C\\uDD3C\\uD87E\\uDD58\\u0045\\uF9A1','\\u135E\\u2F15\\uD835\\uDC72\\u1DE8\\u0061\\u3399\\uF940\\u0065\\uD838\\uDC3D\\u0045\\u11E9\\u0734\\u0301\\u1E67','"
        "\\u0061\\uD838\\uDD33\\u320E\\u0065\\uD835\\uDEBD\\u2DFF\\uD835\\uDCD0\\u2FA1\\uFBD9\\uFA61\\u0065\\u0065\\uFE5B\\u33BB','\\uFBF5\\u0407\\uD83B\\uDE9B\\u2"
        "026\\uD806\\uDD3E\\u2FBA\\uFC94\\uD835\\uDE6B\\u3276\\u0301\\uFA99\\u1180\\u0045\\u24D5','\\u0301\\uAC00\\u1DD3\\uD835\\uDE1B\\uFA8E\\u1F5B\\u33D7\\uFCFD"
        "\\uFE96\\uF939\\u32A2\\u00D3\\u1F2E\\u0329','\\u08E1\\u1ABF\\u3245\\u24D5\\u1AC0\\u0045\\u01D6\\u33D6\\uD83C\\uDE39\\u2470\\uFA3A\\u0308\\u11F1\\uD835\\uDF"
        "F4','\\u1180\\u0332\\uD806\\uDE47\\uD835\\uDD02\\uFFCF\\uF959\\u0301\\uFF6A\\uD835\\uDE8B\\u059D\\u0301\\u05B4\\u0045\\uFE35','\\u0061\\u0323\\u0061\\u2FA"
        "F\\u2F78\\uD83B\\uDE0A\\uD835\\uDD4F\\uAC00\\uD835\\uDD3C\\u2470\\uD807\\uDD97\\u08E4\\u0744\\uFA33','\\uD835\\uDD0D\\u1ECD\\uFC47\\uFCA1\\uFF4B\\u0154\\u"
        "2495\\uFCA5\\u1F85\\uD835\\uDD77\\uFE9B\\u0308\\uD834\\uDD82\\u2284','\\uD87E\\uDDB9\\u0045\\uD835\\uDEF9\\uD87E\\uDCAE\\uD83B\\uDE90\\u0B3C\\uD835\\uDC67"
        "\\uD83A\\uDCD3\\u0369\\u0301\\uD835\\uDC8A\\uD83B\\uDE69\\uF936\\u0061','\\u2F47\\uAC00\\uAC00\\u2F8F\\u0312\\u0308\\u0301\\uFB30\\u1FD6\\uFF07\\uD835\\uD"
        "D16\\uFCEE\\u32FD\\uAC00','\\u1DF0\\u0061\\u0A4D\\uD835\\uDD82\\uFA30\\u2FB8\\uD87E\\uDCEB\\u1F3E\\u0065\\uD835\\uDC76\\u1EA6\\uD87E\\uDC99\\u0061\\u03CC'"
        ",'\\u0323\\uFA5F\\uD87E\\uDC2F\\uFC91\\u1DCE\\u0045\\uF912\\u0301\\uD801\\uDF9E\\uD835\\uDE82\\u0308\\u205F\\u1DDB\\uD835\\uDF4B','\\uD835\\uDC00\\uD835\\"
        "uDDED\\uD835\\uDEA0\\u2F72\\u2165\\uD835\\uDE98\\uD835\\uDF56\\u1F28\\u0045\\uFBF6\\uFC33\\u0301\\u0045\\u0485','\\u0065\\u2F54\\uD83B\\uDEB2\\uD835\\uDD3"
        "4\\uD835\\uDF95\\uFC29\\u0045\\uAC00\\uF99C\\u0301\\u323E\\u0301\\uD835\\uDF0C\\uD83C\\uDE38','\\u0065\\uD835\\uDD19\\uD83C\\uDE51\\uFB55\\u0061\\u00C2\\u"
        "115F\\u0065\\u0308\\uD835\\uDD94\\u0323\\uF982\\u1FEF\\u010F','\\u2081\\uD838\\uDC14\\u0045\\u2FB8\\u09CB\\uD801\\uDFA4\\uD87E\\uDC68\\uD835\\uDE39\\u0045"
        "\\u00C8\\u0453\\u1E8E\\u0061\\uFA38','\\uAC00\\uFD54\\uD83B\\uDE8B\\u0308\\uFB52\\u0301\\uD87E\\uDDE2\\u0065\\uFA65\\u0065\\u0323\\u0E33\\u08EC\\uA6F0','"
        "\\uF9DC\\u1E7E\\uAC00\\uD83B\\uDEA6\\uAC00\\u1F87\\uFAA1\\u01E3\\uFD6D\\u0323\\uD87E\\uDD7C\\uD83B\\uDE35\\u2033\\u0308','\\u0308\\uD835\\uDD55\\uD87E\\uDD"
        "12\\uAC00\\u0065\\u2158\\u0308\\u0065\\u0308\\uD835\\uDC71\\uD804\\uDE36\\uD87E\\uDCBF\\u2F21\\uFE51','\\uF9C1\\u0323\\uFE88\\uD87E\\uDD2B\\u0045\\u0061\\"
        "u332A\\u04D0\\u0045\\uAC00\\uFF3D\\u3182\\uFDFA\\u33FC'];";
    auto r = rt.evaluate(samples + "const h = (s) => { let x = 0; for (let i = 0; i < s.length; i++) x = (x * 31 + s.charCodeAt(i)) % 1000003; return x; };"
                         "S.flatMap((s) => ['NFC', 'NFD', 'NFKC', 'NFKD'].map((f) => h(s.normalize(f)))).join()", "t");
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(utf8(*rt.toString(r.value)),
              "454263,302879,70201,899192,435874,379012,621645,215023,483647,237134,972624,952342,5657,448926,968888,710185,77913,142559,60630,93"
              "1731,211981,902842,528916,865550,671466,846373,445692,873954,667820,418378,433832,633934,353423,361462,20734,566992,903621,453793,"
              "370944,340609,424220,459565,623976,531941,182582,977865,299005,452046,732390,788251,637313,782271,423978,952326,8236,413677,722816"
              ",722816,134373,134373,148896,831797,209090,678057,187798,353365,247202,638903,984633,165162,220189,928750,129385,168202,185187,428"
              "464,328680,841191,49998,263775,97039,328050,421488,133285,263281,292392,512156,216014,994084,661917,498376,713994,559677,671874,34"
              "2299,504231,267093,267093,960381,960381,416876,932742,797001,716581,247079,942439,757191,636552,366714,283951,241005,386984,399924"
              ",405616,262729,679816,805716,262312,631719,862421,999179,711636,294913,267615,706386,737478,506391,74223,706018,992218,602934,3126"
              "44,316535,707023,145956,839175,893964,715446,964834,912410,732952,732952,896916,918082,313585,347325,196816,230556,349070,83042,44"
              "7602,336706,783432,157922,707354,70974,565007,971656,373787,196986,31996,404094,935508,676522,985342,985342,175730,305916,280953,8"
              "05168,491795,270991,865380,907050,215369,737206,381517,559038,457645,33594,389138,389138,617028,617028,707032,550743,826680,170936"
              ",296235,512915,708713,624685,823177,823177,134766,134766,395809,810495,990171,413228,887281,672263,280468,547271,623688,623688,598"
              "910,598910,12666,44859,694663,782615,303617,370165,450397,150199,477556,822352,121445,792452,252852,580642,361715,963174,668011,56"
              "1960,597763,109957,180107,566998,608896,962807,613571,649334,205260,562849,944146,932198,889344,771830");
    r = rt.evaluate("['Cr\\u00E8me Br\\u00FBl\\u00E9e'.normalize('NFD').replace(/[\\u0300-\\u036f]/g, ''), '\\uFF21\\uFF11\\u338F'.normalize('NFKC'), 'e\\u0301'.normalize().length, '\\uD800x'.normalize('NFKD').length].join('|')", "t");
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(utf8(*rt.toString(r.value)), "Creme Brulee|A1kg|1|2");
}

// Hangul by its algorithm: a syllable into its jamo and back (daangn.com took its jamo
// ranges from "각힣".normalize("NFD"), and its module stopped on the missing ones).
TEST(Js, NormalizeHangul) {
    Runtime rt;
    auto r = rt.evaluate("[...'\\uAC01\\uD7A3'.normalize('NFD')].map(c => c.charCodeAt(0).toString(16)).join() + '|' +"
                         "('\\u1100\\u1161\\u11A8x'.normalize() === '\\uAC01x') + '|' + '\\uAC00'.normalize('NFKD').length + '|' +"
                         "(() => { try { 'a'.normalize('nfc'); return 'no'; } catch (e) { return e.name; } })()", "t");
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(utf8(*rt.toString(r.value)), "1100,1161,11a8,1112,1175,11c2|true|2|RangeError");
}

// WebAssembly: a module clang made from C (t1.c: loops, i64, floats, a switch, a table of
// functions, an imported function, memory and a string), run as the native build ran it.
static const char* kWasmModule = R"(new Uint8Array([
0,97,115,109,1,0,0,0,1,41,8,96,1,127,1,127,96,0,0,96,2,127,127,1,127,96,1,127,1,126,96,1,127,1,124,96,2,125,125,1,125,96,2,126,126,1,126,96,
0,1,127,2,16,1,3,101,110,118,8,104,111,115,116,95,108,111,103,0,0,3,13,12,1,2,3,4,5,0,0,0,6,0,2,7,4,5,1,112,1,4,4,5,3,1,0,2,6,63,10,127,1,
65,176,136,4,11,127,0,65,128,8,11,127,0,65,176,8,11,127,0,65,176,8,11,127,0,65,176,136,4,11,127,0,65,128,8,11,127,0,65,176,136,4,11,127,0,
65,128,128,8,11,127,0,65,0,11,127,0,65,1,11,7,143,2,23,6,109,101,109,111,114,121,2,0,17,95,95,119,97,115,109,95,99,97,108,108,95,99,116,111,
114,115,0,1,3,97,100,100,0,2,5,102,105,98,54,52,0,3,4,100,115,117,109,0,4,4,102,109,105,120,0,5,2,115,119,0,6,3,99,114,99,0,7,8,99,97,108,
108,104,111,115,116,0,8,4,100,105,118,115,0,9,3,114,101,99,0,10,8,105,110,100,105,114,101,99,116,0,11,25,95,95,105,110,100,105,114,101,99,
116,95,102,117,110,99,116,105,111,110,95,116,97,98,108,101,1,0,5,104,101,108,108,111,0,12,12,95,95,100,115,111,95,104,97,110,100,108,101,3,
1,10,95,95,100,97,116,97,95,101,110,100,3,2,11,95,95,115,116,97,99,107,95,108,111,119,3,3,12,95,95,115,116,97,99,107,95,104,105,103,104,3,4,
13,95,95,103,108,111,98,97,108,95,98,97,115,101,3,5,11,95,95,104,101,97,112,95,98,97,115,101,3,6,10,95,95,104,101,97,112,95,101,110,100,3,7,
13,95,95,109,101,109,111,114,121,95,98,97,115,101,3,8,12,95,95,116,97,98,108,101,95,98,97,115,101,3,9,9,9,1,0,65,1,11,3,10,6,8,10,165,7,12,
2,0,11,7,0,32,1,32,0,106,11,161,1,2,1,127,3,126,2,64,32,0,65,1,78,13,0,66,0,15,11,32,0,65,7,113,33,1,2,64,2,64,32,0,65,8,79,13,0,66,1,33,2,
66,0,33,3,12,1,11,32,0,65,248,255,255,255,7,113,33,0,66,1,33,2,66,0,33,3,3,64,32,2,32,3,32,2,124,34,3,124,34,2,32,3,32,2,124,34,2,124,34,3,
32,2,32,3,124,34,2,124,34,3,32,2,32,3,124,34,3,124,33,2,32,0,65,120,106,34,0,13,0,11,11,2,64,32,1,69,13,0,32,3,33,4,3,64,32,4,32,2,34,3,124,
33,2,32,3,33,4,32,1,65,127,106,34,1,13,0,11,11,32,3,11,248,1,2,2,127,2,124,65,1,33,1,2,64,32,0,65,1,78,13,0,68,0,0,0,0,0,0,0,0,15,11,32,0,
65,3,113,33,2,2,64,2,64,32,0,65,4,79,13,0,68,0,0,0,0,0,0,0,0,33,3,12,1,11,32,0,65,252,255,255,255,7,113,33,0,65,0,33,1,68,0,0,0,0,0,0,0,0,
33,3,68,0,0,0,0,0,0,240,63,33,4,3,64,32,3,68,0,0,0,0,0,0,240,63,32,4,163,160,68,0,0,0,0,0,0,240,63,32,1,65,2,106,184,163,160,68,0,0,0,0,0,0,
240,63,32,1,65,3,106,184,163,160,68,0,0,0,0,0,0,240,63,32,1,65,4,106,34,1,184,163,160,33,3,32,4,68,0,0,0,0,0,0,16,64,160,33,4,32,0,32,1,71,
13,0,11,32,1,65,1,106,33,1,11,2,64,32,2,69,13,0,3,64,32,3,68,0,0,0,0,0,0,240,63,32,1,184,163,160,33,3,32,1,65,1,106,33,1,32,2,65,127,106,34,
2,13,0,11,11,32,3,11,19,0,32,0,67,0,0,0,63,148,32,1,67,0,0,128,62,148,146,11,37,1,1,127,65,127,33,1,2,64,32,0,65,5,75,13,0,32,0,65,2,116,65,
152,136,128,128,0,106,40,2,0,33,1,11,32,1,11,202,1,1,4,127,2,64,32,0,65,1,78,13,0,65,0,15,11,65,3,33,1,65,127,33,2,3,64,32,1,65,255,1,113,
32,2,115,34,2,65,30,116,65,31,117,65,160,134,226,237,126,113,65,0,32,2,65,1,113,107,65,160,134,226,237,126,113,32,2,65,1,118,115,34,3,65,1,
118,115,34,4,65,26,116,65,31,117,65,160,134,226,237,126,113,32,3,65,26,116,65,31,117,65,144,131,241,182,7,113,32,2,65,26,116,65,31,117,65,
200,193,184,219,3,113,32,2,65,27,116,65,31,117,65,228,160,220,237,1,113,32,2,65,28,116,65,31,117,65,178,144,238,246,0,113,32,2,65,29,116,65,
31,117,65,153,136,183,59,113,32,4,65,6,118,115,115,115,115,115,115,33,2,32,1,65,7,106,33,1,32,0,65,127,106,34,0,13,0,11,32,2,65,127,115,11,
16,0,32,0,65,1,116,16,128,128,128,128,0,65,1,106,11,7,0,32,0,32,1,127,11,179,1,1,5,127,65,1,33,1,2,64,32,0,65,2,72,13,0,32,0,65,127,106,34,
2,65,7,113,33,3,2,64,2,64,32,0,65,126,106,65,7,79,13,0,65,1,33,1,12,1,11,65,0,33,4,65,0,32,2,65,120,113,107,33,5,65,1,33,1,3,64,32,0,32,4,
106,34,2,65,121,106,32,2,65,122,106,32,2,65,123,106,32,2,65,124,106,32,2,65,125,106,32,2,65,126,106,32,2,65,127,106,32,2,32,1,108,108,108,
108,108,108,108,108,33,1,32,5,32,4,65,120,106,34,4,71,13,0,11,32,0,32,4,106,33,0,11,32,3,69,13,0,3,64,32,0,32,1,108,33,1,32,0,65,127,106,33,
0,32,3,65,127,106,34,3,13,0,11,11,32,1,11,30,0,32,1,32,0,65,2,116,65,128,136,128,128,0,106,40,2,0,17,128,128,128,128,0,128,128,128,128,0,11,
8,0,65,140,136,128,128,0,11,11,55,1,0,65,128,8,11,48,1,0,0,0,2,0,0,0,3,0,0,0,104,101,108,108,111,32,119,97,115,109,0,0,10,0,0,0,20,0,0,0,30,
0,0,0,255,255,255,255,255,255,255,255,77,0,0,0,0,150,1,4,110,97,109,101,0,8,7,116,49,46,119,97,115,109,1,101,13,0,8,104,111,115,116,95,108,
111,103,1,17,95,95,119,97,115,109,95,99,97,108,108,95,99,116,111,114,115,2,3,97,100,100,3,5,102,105,98,54,52,4,4,100,115,117,109,5,4,102,
109,105,120,6,2,115,119,7,3,99,114,99,8,8,99,97,108,108,104,111,115,116,9,4,100,105,118,115,10,3,114,101,99,11,8,105,110,100,105,114,101,99,
116,12,5,104,101,108,108,111,7,18,1,0,15,95,95,115,116,97,99,107,95,112,111,105,110,116,101,114,9,10,1,0,7,46,114,111,100,97,116,97,0,38,9,
112,114,111,100,117,99,101,114,115,1,12,112,114,111,99,101,115,115,101,100,45,98,121,1,5,99,108,97,110,103,6,49,57,46,49,46,55,0,73,15,116,
97,114,103,101,116,95,102,101,97,116,117,114,101,115,4,43,10,109,117,108,116,105,118,97,108,117,101,43,15,109,117,116,97,98,108,101,45,103,
108,111,98,97,108,115,43,15,114,101,102,101,114,101,110,99,101,45,116,121,112,101,115,43,8,115,105,103,110,45,101,120,116]))";

TEST(Js, WebAssemblyRunsWhatClangMade) {
    const std::string setup = std::string("const bytes = ") + kWasmModule + ";\n" + R"(
        const m = new WebAssembly.Module(bytes);
        const e = new WebAssembly.Instance(m, { env: { host_log: (x) => x + 1000 } }).exports;
        const mem = new Uint8Array(e.memory.buffer);
        let s = ''; for (let i = e.hello(); mem[i]; i++) s += String.fromCharCode(mem[i]);
    )";
    EXPECT_EQ(run(setup + "[e.add(2,3), e.fib64(90), e.dsum(1000), e.fmix(3.5, 1.25), e.sw(0), e.sw(5), e.sw(9), e.sw(2), e.crc(200) >>> 0, "
                          "e.callhost(21), e.divs(-7000000000n, 3n), e.divs(9223372036854775807n, 7n), e.rec(10), e.indirect(0, 6), e.indirect(2, 4), s].join(' ')"),
              "5 2880067194370816120 7.485470860550343 2.0625 10 77 -1 30 267479299 1043 -2333333333 1317624576693539401 3628800 720 1009 hello wasm");
    EXPECT_EQ(run(setup + "let r; try { e.divs(1n, 0n); } catch (err) { r = (err instanceof WebAssembly.RuntimeError) + ' ' + err.message; } r"),
              "true integer divide by zero");
    EXPECT_EQ(run(setup + "[WebAssembly.validate(bytes), WebAssembly.validate(new Uint8Array([0, 97, 115, 109, 2, 0, 0, 0])), "
                          "WebAssembly.Module.imports(m).map(i => i.module + '.' + i.name + ':' + i.kind).join(), typeof e.memory.grow, String(e.memory)].join(' ')"),
              "true false env.host_log:function function [object WebAssembly.Memory]");
    EXPECT_EQ(run("let r; try { new WebAssembly.Module(new Uint8Array([1, 2, 3])); } catch (err) { r = err instanceof WebAssembly.CompileError; } r"), "true");
}

// WebAssembly.Memory, Table and Global made from JavaScript.
TEST(Js, WebAssemblyObjects) {
    EXPECT_EQ(run("const m = new WebAssembly.Memory({ initial: 1, maximum: 3 }); const b = m.buffer;"
                  "[b.byteLength, m.grow(1), m.buffer.byteLength, m.buffer === b, m.buffer === m.buffer].join()"),
              "65536,1,131072,false,true");
    // Grown, by nothing too, the buffer there was is detached, and so are views of it.
    EXPECT_EQ(run("const m = new WebAssembly.Memory({ initial: 1, maximum: 3 }); const u = new Uint8Array(m.buffer), b = m.buffer; u[5] = 7; m.grow(1);"
                  "const v = new Uint8Array(m.buffer), c = m.buffer; const at = [u.byteLength, b.byteLength, v[5], v.length]; m.grow(0);"
                  "at.concat(v.length, c === m.buffer, new Uint8Array(m.buffer)[5]).join()"),
              "0,0,7,131072,0,false,7");
    EXPECT_EQ(run("const m = new WebAssembly.Memory({ initial: 1, maximum: 1 }); let r; try { m.grow(1); } catch (e) { r = e.name; } r"), "RangeError");
    EXPECT_EQ(run("const g = new WebAssembly.Global({ value: 'i64', mutable: true }, 5n); g.value = 7n;"
                  "const f = new WebAssembly.Global({ value: 'f32' }, 1.1);"
                  "[g.value, f.value === Math.fround(1.1), new WebAssembly.Table({ element: 'anyfunc', initial: 2 }).length].join()"),
              "7,true,2");
}

// Broken modules (bytes changed, cut short): refused, or instantiated; never a crash.
TEST(Js, WebAssemblyTakesBrokenModules) {
    const std::string setup = std::string("const good = ") + kWasmModule + ";\n" + R"(
        let seed = 7, refused = 0, ran = 0;
        const rnd = (n) => { seed = (seed * 1103515245 + 12345) & 0x7fffffff; return seed % n; };
        for (let round = 0; round < 300; round++) {
            const b = good.slice(0, round % 7 == 0 ? rnd(good.length) : good.length);
            for (let k = 0; k < 1 + rnd(4); k++) if (b.length) b[rnd(b.length)] = rnd(256);
            try {
                // (Instantiated, not run: a changed byte can make a loop that never ends.)
                new WebAssembly.Instance(new WebAssembly.Module(b), { env: { host_log: (x) => x } });
                ran++;
            } catch (err) { refused++; }
        }
        refused + ran
    )";
    EXPECT_EQ(run(setup), "300");
}

// Two runtimes on one thread (a page and its frame): one, inside a generator (on a
// coroutine's stack), calls into the other, which ran on the engine stack's top, where the
// first's frames still were: those were overwritten, and its unwinding crashed (SIGILL on
// daum.net with Google's ad safeframe).
TEST(Js, AnotherRuntimeCalledFromACoroutine) {
    Runtime a, b;
    a.setStepBudget(5'000'000);
    b.setStepBudget(5'000'000);
    int n = 0;
    a.method(a.global(), u"callB", 0, [&b, &n](Runtime&, const Value&, std::span<const Value>) -> Value {
        // (Its own names each time: evaluated again, `let` would be declared twice.)
        const std::string k = std::to_string(n++);
        const Runtime::Result r = b.evaluate("function f" + k + "(n) { return n ? f" + k + "(n - 1) + 1 : 0 } let s" + k + " = 0; for (let i = 0; i < 200; ++i) s" + k +
                                             " += f" + k + "(40); s" + k);
        return Value::number(r.ok ? b.toNumber(r.value) : -1);
    });
    const Runtime::Result r = a.evaluate(R"(
        function deep(n) { return n ? deep(n - 1) : 0 }
        function* g() { const x = callB(); yield x; }
        let out = [];
        for (let i = 0; i < 20; ++i) {
            out.push(g().next().value);
            try { deep(200); throw new Error('x') } catch (e) { out.push(e.message) }
        }
        (async () => { await 0; out.push(callB()) })();
        out.slice(0, 2).join())");
    ASSERT_TRUE(r.ok) << r.error;
    EXPECT_EQ(utf8(a.toStringValue(r.value)), "8000,x");
}

// `break` out of a labeled block inside a block scope a closure sees (a catch's here,
// Google's ad frames): it leaves the scopes entered inside the label, not the one
// around it (which the compiled code went on reading its variables through).
TEST(Js, BreakOutOfALabeledBlockKeepsTheScopeAroundIt) {
    EXPECT_EQ(run("(function () { var l = 5, r = [];"
                  "  try { throw 1 } catch (a) {"
                  "    const f = () => a;"
                  "    b: { try { r.push(f()); break b } catch (e) {} r.push('no') }"
                  "    r.push(l, a, f());"
                  "    c: { let k = 2; const g = () => k; if (g()) break c; }"
                  "    r.push(l, a);"
                  "  }"
                  "  return r.join() })()"),
              "1,5,1,1,5,1");
}

// A name a function inside a with statement finds in the global object, until the with's
// object has it: then it's that object's (a cache of where it was found once said global).
TEST(Js, AWithsObjectGainingANameIsFoundThereAfterwards) {
    EXPECT_EQ(run("var shadow = 'global', o = {}, g, before;"
                  "with (o) { g = function () { return shadow; }; }"
                  "for (var i = 0; i < 3000; i++) before = g();"
                  "o.shadow = 'o';"
                  "before + ',' + g()"),
              "global,o");
}

// The JIT (jit.h): loops long enough to be compiled partway through, through each of its
// fast paths (numbers, bits and shifts past 32 bits, compares with NaN, -0, truthiness, a
// register that held a string, constants) and out of them; the same as the interpreter
// gives (XWEB_NO_JIT=1).
TEST(Js, MachineCodeAgreesWithTheInterpreter) {
    EXPECT_EQ(run(
                  "(function () {\n"
                  "  var out = [];\n"
                  "  // numbers, bits, compares, truthiness, NaN and -0, strings in registers: each loop runs\n"
                  "  // long enough to be compiled partway through\n"
                  "  var s = 0, h = 0x12345678, c = 0, nan = 0, negz = 0, str = '', t = 0, f = 1.5;\n"
                  "  for (var i = 0; i < 6000; i++) {\n"
                  "    s += i * 0.5 - (i & 7);\n"
                  "    h = ((h << 5) | (h >>> 27)) ^ (i * 2654435761);\n"
                  "    h = (h + 0x9e3779b9) | 0;\n"
                  "    h = h >> 1 ^ ~h;\n"
                  "    var big = 4294967296 + i;\n"
                  "    c += (big | 0) === i ? 1 : 0;\n"
                  "    var q = (i % 3 ? 0 : Infinity) * 0;\n"
                  "    if (q !== q) nan++;\n"
                  "    if (Object.is(-(i & 1 ? 0 : -0), i & 1 ? -0 : 0)) negz++;\n"
                  "    if (i % 500 === 0) str = 'x' + i;\n"
                  "    var k = i;\n"
                  "    k = 'k';\n"
                  "    k = i;\n"
                  "    if (k < 3000 && !(k >= 2999)) t++;\n"
                  "    if (null || undefined || 0 || -0 || NaN || false) t += 1000;\n"
                  "    f = f / 1.0001 + (i >= 5999);\n"
                  "  }\n"
                  "  out.push(s, h, c, nan, negz, str, t, f);\n"
                  "  var u = 0, j = 0;\n"
                  "  for (j = 0; j < 7000; j++) u = (u + j) >>> 3;\n"
                  "  out.push(u, j);\n"
                  "  return out.join();\n"
                  "})()\n"),
              "8977500,-1444690737,6000,2000,6000,x5500,2999,1.823242149388812,999,7000");
}

// The JIT's calls out (vm.cc's JitHelpers): array elements (holes, past the end, a
// string, a typed array, a frozen array), properties by shapes (and a getter, which isn't
// theirs), a global changed from outside, block and closure variables; as the
// interpreter gives.
TEST(Js, MachineCodeCallsOutAsTheInterpreterWould) {
    EXPECT_EQ(run(
                  "(function () {\n"
                  "  var out = [];\n"
                  "  var a = [1, 2, , 4, 'five'], ta = new Int32Array(8), fz = Object.freeze([9, 9]);\n"
                  "  var o = { x: 1, y: 'y' }, acc = { get g() { return 7 } }, sum = 0, str = '', got = 0;\n"
                  "  globalThis.G = 0;\n"
                  "  var fns = [];\n"
                  "  for (var i = 0; i < 6000; i++) {\n"
                  "    var k = i % 6;\n"
                  "    var v = a[k];                       // dense, a hole, past the end, a string\n"
                  "    if (v === undefined) sum += 1000; else if (typeof v === 'string') str = v; else sum += v;\n"
                  "    ta[i & 7] = i; sum += ta[(i + 1) & 7];   // typed array, both ways\n"
                  "    fz[0] = i;                          // frozen: not written\n"
                  "    o.x = o.x + 1; o.y = str;           // shapes: own data\n"
                  "    got += acc.g;                       // a getter: the interpreter's\n"
                  "    G = G + 1;                          // a global, read and written\n"
                  "    if (i === 3000) globalThis.G = 0.5; // changed from outside\n"
                  "    let b = i;                          // a block's, seen by a closure\n"
                  "    if (i % 1000 === 0) fns.push(() => b);\n"
                  "  }\n"
                  "  out.push(sum, str, ta.join('|'), fz[0], o.x, o.y, got, G, fns.map(f => f()).join(':'));\n"
                  "  var counter = 0;\n"
                  "  function bump() { counter++ }       // a closure's variable, from outside\n"
                  "  for (var j = 0; j < 5000; j++) { bump(); counter += 2 }\n"
                  "  out.push(counter);\n"
                  "  return out.join();\n"
                  "})()\n"),
              "19962028,five,5992|5993|5994|5995|5996|5997|5998|5999,9,6001,five,42000,2999.5,0:1000:2000:3000:4000:5000,15000");
}

// A place whose fast path keeps saying no is done whole by a call out (JitHelpers::wholly),
// the function around it machine code still: each function here is run hot over values of
// every kind, and gives what a fresh one (the interpreter's) gives for the same ones, what's
// thrown and where from included.
TEST(Js, PlacesDoneWholeAsTheInterpreterWould) {
    EXPECT_EQ(run(R"X((function () {
  const odd = () => {
    class P { get x() { return this.v } set x(n) { this.v = n * 2 } }
    const p = new P; p.v = 3;
    const fz = Object.freeze({ x: 1, 0: 'z' });
    const bad = { get x() { throw new RangeError('no x') }, set x(v) { throw new RangeError('not x') }, valueOf() { return 7 } };
    const dict = { x: 5 }; for (let i = 0; i < 80; i++) dict['k' + i] = i; delete dict.k3;
    const px = new Proxy({ x: 9 }, { get: (t, k) => k in t ? t[k] : 'px', set: (t, k, v) => (t[k] = v, true) });
    return [p, fz, bad, dict, px, null, undefined, 'str', 12, true, Symbol.iterator, 10n, [1, 2, 3], new Uint8Array(3),
            { x: 'own' }, Object.create({ x: 'up' }), Object.create(null), function f() {}, new Date(0), /r/, { valueOf() { return '1' } }];
  };
  const bodies = [
    ['a', 'return a.x'], ['a', 'a.x = 4; return a.x'], ['a', '"use strict"; a.x = 4; return a.x'],
    ['a', 'return a["x"] + String(a[0])'], ['a, k', 'return a[k]'], ['a, k', 'a[k] = 5; return a[k]'],
    ['a, k', '"use strict"; a[k] = 5; return a[k]'], ['a', 'return a == 1'], ['a', 'return a != "1"'], ['a, k', 'return a == k'],
    ['a', 'return a + 1'], ['a, k', 'return a + k'], ['a', 'try { return a.x } finally { a = 1 }'],
    ['a', 'try { a.x = 1 } finally { try { a = a + 1 } finally { k9 = 1 } } return a'],
    ['a', 'for (const i of [1, 2]) { try { if (i == a) continue; if (a == null) break; return a.x } finally { k9 = i } } return k9'],
    ['a', 'try { return a.x } catch (e) { return "c:" + e.message } finally { k9 = 2 }'],
    ['a', ''], ['a', 'return typeof nowhere9 + (a == 12 ? nowhere9 : 1)'], ['a', 'return gv9(a)'],
    ['a', 'this.q = a; try { return a } finally { this.w = 1 }'],
  ];
  globalThis.k9 = 0;
  globalThis.gv9 = v => typeof v;
  const say = (f, a, k, make) => {
    try {
      const v = make ? new f(a, k) : f(a, k);
      if (make) return 'made ' + (v === a) + Object.keys(v ?? {}).join();
      return typeof v + ':' + (typeof v === 'object' && v ? Object.prototype.toString.call(v) : String(v));
    } catch (e) { return 'threw ' + (e && e.name) + ': ' + (e && e.message) + ' ' + /:(\d+)/.exec(String(e.stack))?.[1] }
  };
  const wrong = [];
  let asked = 0;
  const keys = ['x', 0, 1, -1, 1.5, 'length', Symbol.iterator, null, { toString() { return 'x' } }];
  for (const [params, body] of bodies)
    for (const make of [false, true]) {
      const hot = new Function(params, body);
      const caller = (a, k) => say(hot, a, k, make);
      for (let turn = 0; turn < 40; turn++) {
        const mine = odd(), its = odd();
        for (let i = 0; i < mine.length; i++) {
          const k = keys[(turn + i) % keys.length];
          const got = caller(mine[i], k);
          if (turn % 8 === 7) {
            const want = say(new Function(params, body), its[i], k, make);
            asked++;
            if (got !== want) wrong.push(body + ' #' + i + ' ' + String(k?.toString === keys[8].toString ? 'obj' : k) + (make ? ' new' : '') + ': ' + got + ' not ' + want);
          }
        }
      }
    }
  return asked + ' ' + wrong.length + ' ' + wrong.slice(0, 6).join('\n');
})())X"),
              "4200 0 ");
}

// Which names an inner function takes from outside, and which are its own (vm.cc's
// namesIn): defaults, blocks, loops, switches, catches and fields.
TEST(Js, InnerFunctionsTakeOnlyWhatIsNotTheirs) {
    EXPECT_EQ(run(R"X((function () {
  const out = [], x = 'outer', y = 'Y';
  // Each reads the outer name although it has one of its own somewhere.
  function M(b, c) {
    const fs = [];
    for (let i = 0; i < 3; i++) fs.push(() => i);                       // really taken
    for (let i = 0; i < 2; i++) fs.push((i) => i);                      // its own
    fs.push((a = b) => { var b = 9; return a + ':' + b; });             // a default: the outer b
    fs.push(() => { switch (c) { case 4: let c = 5; return 'in' } return 'out' });   // on the outer c
    fs.push(() => { const r = []; for (const c of [b, 1]) r.push(c); return r.join('') + c; });
    fs.push(() => { { let c = 8; } return c; });                        // past the block: outer
    fs.push(() => { try { throw 1 } catch (b) { b = 2 } return b; });
    fs.push(() => new (class { c = c; constructor(c) { this.d = c } })(6).c);   // a field: the outer c
    fs.push(() => { const { c: q = c } = {}; return q; }, () => ({ b }).b);
    fs.push(function b() { return typeof b; }, () => (() => { let b = 0; return c; })());
    b++; c += 0;
    return fs.map(f => f()).join();
  }
  for (let k = 0; k < 30; k++) out[k % 2] = M(3, 4);
  return out.join('\n') + x + y;
})()
)X"),
              R"X(0,1,2,,,4:9,in,414,4,4,4,4,4,function,4
0,1,2,,,4:9,in,414,4,4,4,4,4,function,4outerY)X");
}

// Strings read, measured and let go of by the machine code, and an array read past its end.
TEST(Js, MachineCodeReadsStrings) {
    EXPECT_EQ(run(R"X((function () {
  const w = 'outer 한글 text'.repeat(3), out = [];
  let g = 'global';
  function f(s, t) {
    let h = 0, u = s, a = ['p', t], n = 0;
    for (let i = 0; i < 400; i++) {
      h = (h * 31 + w.charCodeAt(i % w.length)) | 0;            // from outside
      h = (h + u.length + a.length + (s + i).length) | 0;       // the last holder of a string
      const c = u.charCodeAt(i % 5 - 1);                        // before the start: NaN
      if (c === c) h = (h ^ c) | 0; else n++;
      if (i % 3 === 0) u = w.slice(i % 9, 30); else if (i % 3 === 1) u = u.slice(1); else u = g;   // parts, each let go of
      if (i % 50 === 0) { g = g + i; a[a.length] = u; }
      t = t.length; t = 'back' + t;                              // a string's place taken by a number
    }
    return [h, n, u, g.length, a.length, t, 'x'.charCodeAt(1.5), 'xy'.charCodeAt(1.5), 'x'.charCodeAt()].join();
  }
  for (let k = 0; k < 6; k++) out.push(f('start' + k, 'tee'));
  const past = [];
  const read = (a, i) => a[i];
  for (let i = 0; i < 300; i++) past[i >>> 2] |= i;
  for (let i = 0; i < 300; i++) read([1, , 3], i % 5);
  out.push(past.length + ' ' + past[74] + ' ' + read([1, , 3], 1) + read([], 0));
  Array.prototype[1] = 'inherited'; Object.prototype[7] = 'far';
  out.push(read([1, , 3], 1) + read([], 7) + read([], 6)); delete Array.prototype[1]; delete Object.prototype[7];
  const own = String.prototype.charCodeAt;
  String.prototype.charCodeAt = function () { return 1; };
  out.push(f('s', 't')); String.prototype.charCodeAt = own;
  out.push(encodeURIComponent('a é한😀/'));
  return out.join('\n');
})())X"),
              R"X(1651798863,80,er 한글 textouter 한글 textoute,27,10,back5,NaN,121,120
-1621378064,80,er 한글 textouter 한글 textoute,48,10,back5,NaN,121,120
-1108633747,80,er 한글 textouter 한글 textoute,69,10,back5,NaN,121,120
1166786390,80,er 한글 textouter 한글 textoute,90,10,back5,NaN,121,120
-1335897837,80,er 한글 textouter 한글 textoute,111,10,back5,NaN,121,120
-487156108,80,er 한글 textouter 한글 textoute,132,10,back5,NaN,121,120
75 299 undefinedundefined
inheritedfarundefined
1861975517,0,er 한글 textouter 한글 textoute,153,10,back5,1,1,1
a%20%C3%A9%ED%95%9C%F0%9F%98%80%2F)X");
}

// Numbers kept in machine registers from one instruction to the next (jit.cc's Known): a
// hash as pages have it, a register's kind changing under it, and elements added to arrays.
TEST(Js, MachineCodeKeepsNumbersInRegisters) {
    EXPECT_EQ(run(R"X((function () {
  // SHA-256, as a page's script has it: sums past 32 bits, undefined |= at an array's end.
  function sha(text) {
    const K = [], H = [];
    for (let n = 2, c = 0; c < 64; n++) {
      let prime = true;
      for (let f = 2; f * f <= n; f++) if (n % f === 0) { prime = false; break; }
      if (!prime) continue;
      const part = x => ((x - Math.floor(x)) * 4294967296) | 0;
      if (c < 8) H[c] = part(Math.sqrt(n));
      K[c++] = part(Math.cbrt(n));
    }
    const w = [], len = text.length;
    for (let i = 0; i < len; i++) w[i >>> 2] |= (text.charCodeAt(i) & 255) << (24 - i % 4 * 8);
    w[len >>> 2] |= 128 << (24 - len % 4 * 8);
    const end = ((len + 8 >>> 6) << 4) + 15;
    while (w.length <= end) w[w.length] = 0;
    w[end] = len * 8;
    const W = [];
    for (let at = 0; at < w.length; at += 16) {
      let a = H[0], b = H[1], c = H[2], d = H[3], e = H[4], f = H[5], g = H[6], h = H[7];
      for (let n = 0; n < 64; n++) {
        if (n < 16) W[n] = w[at + n] | 0;
        else {
          const x = W[n - 15], y = W[n - 2];
          W[n] = ((x << 25 | x >>> 7) ^ (x << 14 | x >>> 18) ^ x >>> 3) + W[n - 7] + ((y << 15 | y >>> 17) ^ (y << 13 | y >>> 19) ^ y >>> 10) + W[n - 16];
        }
        const t = h + ((e << 26 | e >>> 6) ^ (e << 21 | e >>> 11) ^ (e << 7 | e >>> 25)) + (e & f ^ ~e & g) + K[n] + W[n];
        const u = ((a << 30 | a >>> 2) ^ (a << 19 | a >>> 13) ^ (a << 10 | a >>> 22)) + (a & b ^ a & c ^ b & c);
        h = g, g = f, f = e, e = d + t | 0, d = c, c = b, b = a, a = t + u | 0;
      }
      [a, b, c, d, e, f, g, h].forEach((v, i) => { H[i] = H[i] + v | 0; });
    }
    return H.map(v => (v >>> 0).toString(16).padStart(8, '0')).join('');
  }
  const out = [sha('abc'), sha('x'.repeat(5000))];
  // A register's kind changing between turns: a number, a string, undefined, -0, NaN.
  const kinds = [7, 'ab', undefined, -0, NaN, 4294967301, 0.5, null];
  let s = '', z = 0, m = 0;
  for (let i = 0; i < 4000; i++) {
    let v = kinds[i & 7], q = v;
    const n = (v | 0) + 1;
    v = n + i; q = v; q = q ^ i;
    z = (z + q | 0) + n;
    if (i === 3999 || i === 3995 || i === 3994) s += [n, q, Object.is(kinds[i & 7] % 4, -0), v].join(':') + ' ';
    m = -0 % 8;
  }
  out.push(s + z, Object.is(m, -0));
  // Written at the end and in holes; and where it mayn't be.
  const grown = [], holes = [1, , 3], named = [], frozen = Object.freeze([1]), fixed = [1, 2], sealed = Object.preventExtensions([1]);
  named.x = 1;
  Object.defineProperty(fixed, 'length', { writable: false });
  for (let i = 0; i < 3000; i++) {
    grown[i] = i; holes[1] = i; named[i] = i;
    frozen[1] = i; fixed[2] = i; sealed[1] = i;
  }
  grown[3005] = 1;
  out.push([grown.length, grown[2999], 3002 in grown, holes, named.length, named.x, frozen.length, fixed.length, sealed.length].join());
  return out.join('\n');
})()
)X"),
              R"X(ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad
c59d3c0480cc2d71d8f646e735e92da65450311eec46e81a5db8c7e6e8a92054
1:1:false:3995 1:7:true:3996 1:63:false:4000 120440
true
3006,2999,false,1,2999,3,3000,1,1,2,1)X");
}

// Calls from and into machine code: what they throw, where its guards leave off to the
// interpreter midway, `this`, new objects, a collection while they run.
TEST(Js, CallsInMachineCode) {
    EXPECT_EQ(run(R"X(// Calls from and into machine code: what they throw, where guards leave off, this, new.
(function () {
  var bad = [];
  function eq(a, b, what) { if (a !== b) bad.push(what + ': ' + String(a) + ' not ' + String(b)); }
  var N = 300, i;
  function add(a, b) { return a + b; }
  var s = 0; for (i = 0; i < N; i++) s = add(s, i); eq(s, 44850, 'add');
  eq(add('x', 1), 'x1', 'strings after numbers');
  eq(add({ valueOf: function () { return 4; } }, 1), 5, 'valueOf');
  if (!isNaN(add(1))) bad.push('missing argument');
  eq(add(1, 2, 3), 3, 'extra argument');
  // thrown through machine code, caught outside, and inside
  function thrower(x) { if (x === 250) throw new Error('at ' + x); return x; }
  function mid(x) { return thrower(x) + 1; }
  function outer(x) { try { return mid(x); } catch (e) { return e.message; } }
  for (i = 0; i < N; i++) eq(outer(i), i === 250 ? 'at 250' : i + 1, 'throw ' + i);
  function viaGetter(o) { return o.g; }
  var go = { get g() { throw 7; } };
  for (i = 0; i < N; i++) viaGetter({ g: i });
  try { viaGetter(go); bad.push('getter'); } catch (e) { eq(e, 7, 'getter'); }
  function notFn(f) { return f(); }
  for (i = 0; i < N; i++) notFn(Math.random);
  try { notFn(5); bad.push('no TypeError'); } catch (e) { eq(e instanceof TypeError, true, 'TypeError'); }
  // finally, with a return over a throw
  var fin = 0;
  function withFinally(x) { try { return mid(x); } finally { fin++; } }
  for (i = 0; i < 200; i++) withFinally(i);
  try { withFinally(250); } catch (e) { fin += 1000; }
  eq(fin, 1201, 'finally');
  // too deep, caught, and again
  function deep(n) { return deep(n + 1) + 1; }
  for (i = 0; i < 3; i++) { var name = ''; try { deep(0); } catch (e) { name = e.name; } eq(name, 'RangeError', 'deep'); }
  function fib(n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
  eq(fib(18), 2584, 'fib');
  // this
  function sloppy() { return this; }
  function strict() { 'use strict'; return this; }
  for (i = 0; i < N; i++) { sloppy(); strict(); }
  eq(sloppy(), globalThis, 'sloppy this'); eq(typeof sloppy.call(5), 'object', 'boxed this');
  eq(strict(), undefined, 'strict this'); eq(strict.call(5), 5, 'strict 5');
  var o = { v: 3, get: function () { return this.v; }, arrow: function () { return (() => this.v)(); } };
  for (i = 0; i < N; i++) { eq(o.get(), 3, 'method'); eq(o.arrow(), 3, 'arrow'); }
  // new
  function P(x) { this.x = x; }
  function Q(x) { this.x = x; return { y: x }; }
  function R(x) { this.x = x; return 5; }
  for (i = 0; i < N; i++) { eq(new P(i).x, i, 'new'); eq(new Q(i).y, i, 'new object'); eq(new R(i).x, i, 'new number'); }
  eq(Object.getPrototypeOf(new P(1)), P.prototype, 'prototype');
  class A { constructor(x) { this.x = x; } } class B extends A { constructor(x) { super(x); this.z = (() => this.x)(); } }
  class F { f = 9; constructor() { this.g = this.f; } }
  for (i = 0; i < N; i++) { eq(new B(i).z, i, 'derived'); eq(new F().g, 9, 'fields'); }
  var threw = 0; for (i = 0; i < N; i++) { try { A(); } catch (e) { threw++; } } eq(threw, N, 'class called');
  // collections while machine code calls
  function mk(k) { return { k: k, a: [k, k + 1] }; }
  function keep(k) { var m = mk(k); for (var j = 0; j < 20; j++) mk(j); return m.a[1]; }
  for (i = 0; i < 6000; i++) if (keep(i) !== i + 1) { bad.push('collected'); break; }
  // strings as results and arguments
  function id(x) { return x; }
  var str = ''; for (i = 0; i < N; i++) str = id(str) + id('a'); eq(str.length, N, 'strings');
  // a generator and an async function called from it
  function* g() { yield 1; yield 2; } function sum() { var t = 0; for (var v of g()) t += v; return t; }
  for (i = 0; i < N; i++) eq(sum(), 3, 'generator');
  function viaApply() { return add.apply(null, [1, 2]) + add.call(null, 3, 4); }
  for (i = 0; i < N; i++) eq(viaApply(), 10, 'apply');
  // made again (and then not worth having) while calls further out are still in it
  function again(a, n) { if (n > 0) again(a, n - 1); return a + a; }
  for (i = 0; i < N; i++) again(1, 2);
  eq(again('s', 150), 'ss', 'made again');
  // the place an error is from
  function where(n) {
    var q = add(n, 1);
    return q.nothing.at;
  }
  for (i = 0; i < N; i++) { try { where(i); } catch (e) { var st = e.stack; } }
  eq(/where/.test(st), true, 'stack');
  return bad.length ? bad.slice(0, 5).join(' | ') : 'ok';
})();)X"),
              "ok");
}

// What the parser tells from the next character alone (a label's colon, an arrow), with
// spaces and comments before it; names by their first letters; each function's text.
TEST(Js, NamesAndWhatFollows) {
    EXPECT_EQ(run(R"X((function () {
  var out = [], x = 0, async = 5, $a1 = 1, breaker = 2, inn = 3, ab = 4;
  one /* a comment */ : for (;;) { two
    : for (;;) { break one; } }
  three// and one to the line's end
  : { break three; }
  var f = a /* here */ => a + 1, g = async => async + 1, h = async (b) => b, k = async b => b;
  var m = x
    = 7;
  x /2/ 1;
  out.push(f(1), g(1), typeof h(1).then, typeof k(1).then, m, async, $a1, breaker, inn, ab);
  var t = out ?.5 : 1, s = 1; s >>>= 0; s **= 2; s ??= 4;
  out.push(t, s, (function (p, q) { return (z) => z })(), function inner() { function deep() {} }.toString());
  for (var bad of ['a\n=> 1', 'a /*\n*/ => 1', 'var if', 'one: one: 1', 'x = if']) {
    try { new Function(bad); out.push('ran ' + bad); } catch (e) { out.push(e.name); }
  }
  return out.join();
})())X"),
              "2,2,function,function,7,5,1,2,3,4,0.5,1,(z) => z,function inner() { function deep() {} },"
              "SyntaxError,SyntaxError,SyntaxError,SyntaxError,SyntaxError");
}

// Newer ones of the language's own functions (es_prelude.cc).
TEST(Js, NewerBuiltins) {
    EXPECT_EQ(run(R"X((function () {
  var out = [], a = [3, 1, 2];
  out.push(a.toSorted().join('') + a.toReversed().join('') + a.with(-1, 9).join('') + a.toSpliced(1, 1, 7, 8).join('') + a.join(''));
  out.push([1, 2, 3, 4, 5].copyWithin(0, 3).join(''), new Uint8Array([2, 1]).toSorted().join(''));
  var s = new Set([1, 2, 3]), t = new Set([3, 4]);
  out.push([...s.union(t)].join(''), [...s.intersection(t)].join(''), [...s.difference(t)].join(''), [...s.symmetricDifference(t)].join(''),
           s.isSubsetOf(t), s.isDisjointFrom(new Set([9])));
  out.push([1, 2, 3, 4].values().filter(x => x % 2).map(x => x * 10).toArray().join(), [1, 2, 3].values().drop(1).take(1).toArray().join());
  out.push('\ud800'.isWellFormed(), '\ud800'.toWellFormed() === '�', RegExp.escape('a.b'));
  out.push(new Uint8Array([1, 2, 255]).toBase64(), Uint8Array.fromHex('0aff').join(), Object.keys([]).concat(Object.keys(new Set())).length);
  for (var k in [1]) out.push('key' + k);   // (nothing of theirs to be enumerated)
  return out.join(' ');
})())X"),
              "1232133193782312 45345 12 1234 3 12 124 false true 10,30 2 false true \\x61\\.b AQL/ 10,255 0 key0");
}

// Loops hot enough to be compiled: variables a closure shares, and remainders.
TEST(Js, HotSharedVariables) {
    EXPECT_EQ(run(R"X((function () {
  var n = 0, text = '', mixed = 0, out = [];
  function add(k) { for (var i = 0; i < k; i++) { n += i; n = n % 1000003; mixed = i; } }
  function say(k) { for (var i = 0; i < k; i++) text += i % 3; }
  function kinds(v, k) { for (var i = 0; i < k; i++) mixed += v; }
  function rest(a, b, k) { var r; for (var i = 0; i < k; i++) r = a % b; return r; }
  add(20000); out.push(n);
  say(3000); out.push(text.length, text.slice(-4));
  mixed = 1; kinds(0.5, 3000); out.push(mixed);
  kinds('x', 3); out.push(mixed);
  mixed = 1n; kinds(2n, 3000); out.push(String(mixed));
  out.push(rest(7, 3, 5000), rest(-7, 3, 5000), Object.is(rest(-6, 3, 5000), -0), rest(5.5, 2, 5000), rest(7, 0, 5000),
           rest(-2147483648, -1, 5000) === 0, rest(5, Infinity, 5000), rest('9', 4, 5000), String(rest(9n, 4n, 5000)));
  const fixed = 1;
  function bad(k) { for (var i = 0; i < k; i++) if (i === 2999) fixed += 1; }
  try { bad(3000); } catch (e) { out.push(e.name); }
  function early(k) { for (var i = 0; i < k; i++) late += i; }
  try { early(1); } catch (e) { out.push(e.name); }
  let late = 0; early(3000); out.push(late);
  return out.join();
})())X"),
              "989403,3000,2012,1501,1501xxx,6001,1,-1,true,1.5,NaN,true,5,1,1,TypeError,ReferenceError,4498500");
}

// Small functions that work on their arguments alone, called often enough for the short way.
TEST(Js, HotLeaves) {
    EXPECT_EQ(run(R"X((function () {
  function rot(t, e) { return t >>> e | t << 32 - e; }
  function first(a) { return a; }
  function none(a) { a = 1; }
  function add(a, b) { return a + b; }
  function max(a, b) { if (a > b) return a; return b; }
  var out = [], x = 1, s = 0;
  for (var i = 0; i < 5000; i++) { x = rot(x, 7) + i | 0; first(i); none(i); s = max(add(s, 1), i); }
  out.push(x, s);
  function go(f, a, b, n) { var r; for (var i = 0; i < n; i++) r = f(a, b); return r; }
  // Other kinds of value, and fewer arguments, or more.
  out.push(go(add, 'x', 'y', 3000), go(first, 'kept', 0, 3000), go(none, 'lost', 0, 3000), go(max, 'b', 'a', 3000), add(1), add(1, 2, 3));
  var n = 0, o = {valueOf() { n++; return 5; }};
  out.push(go(add, o, 1, 300), n, go(rot, o, 1, 300), n);
  try { go(add, Symbol(), 1, 3000); } catch (e) { out.push(e.name); }
  const big = {a: [1, 2]};
  out.push(go(first, big, 0, 3000) === big, rot.length, (function f(d) { return d ? f(d - 1) : "deep"; })(100));
  return out.join();
})())X"),
              "333665051,5000,xy,kept,,b,NaN,3,6,300,-2147483646,900,TypeError,true,2,deep");
}

// Array elements and closures' variables, as machine code finds them itself.
TEST(Js, HotPlaces) {
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b))bad.push(m+': '+String(a)+' not '+String(b))}
  function get(a,i){let x=1,y=2,z=3;x=x+y;y=y+z;z=x*y;x=x-1;y=y-2;z=z|0;x=x+z;y=y+x;z=z+y;x=x&255;y=y&255;return a[i]}
  function set(a,i,v){let x=1,y=2,z=3;x=x+y;y=y+z;z=x*y;x=x-1;y=y-2;z=z|0;x=x+z;y=y+x;z=z+y;x=x&255;y=y&255;a[i]=v;return a[i]}
  for(let k=0;k<3000;k++){get([1,2,3],k%3);set([1,2,3],k%3,k)}
  const h=[1,,3];eq(get(h,1),undefined,'hole');Array.prototype[1]='p';eq(get(h,1),'p','hole proto');delete Array.prototype[1];
  eq(get([1,2],-1),undefined,'neg');eq(get([7,2],-0),7,'-0');eq(get([1,2],.5),undefined,'frac');eq(get([1,2],NaN),undefined,'nan');eq(get([1,2],Infinity),undefined,'inf');eq(get([1,2],2),undefined,'end');eq(get([1,2],2**32),undefined,'2^32');eq(get([1,2],1e300),undefined,'big');eq(get(['a','b'],1),'b','str');eq(get('xyz',1),'y','string');eq(get({1:5},1),5,'obj');eq(get([4],'0'),4,'strkey');eq(get(new Uint8Array([9,8]),1),8,'ta');eq(get([1,10n],1),10n,'big');
  const o=[];o['-1']='m';eq(get(o,-1),'m','neg prop');
  const f=Object.freeze([1,2]);eq(set(f,0,9),1,'frozen');const ne=Object.preventExtensions([1,2]);eq(set(ne,0,9),9,'ne');eq(set(ne,2,9),undefined,'ne add');const se=Object.seal([1,2]);eq(set(se,1,5),5,'sealed');
  const a=[1];eq(set(a,3,'x'),'x','grow');eq(a.length,4,'len');eq(set(a,0,'s'),'s','str in');eq(set(a,0,1),1,'num over str');const g=[,1];eq(set(g,0,3),3,'fill');
  const pr=new Proxy([1,2],{get(t,k){return k==='0'?'P':t[k]}});eq(get(pr,0),'P','proxy');class A extends Array{};const sub=A.from([5,6]);eq(get(sub,1),6,'sub');
  const df=[1,2];Object.defineProperty(df,0,{get(){return 'G'},configurable:true});eq(get(df,0),'G','getter');Object.defineProperty(df,1,{value:3,writable:false});eq(set(df,1,8),3,'ro');
  try{(function(){'use strict';set.call(null,f,0,1)})()}catch(e){}
  // One function's code in several closures; scopes collected; names an eval puts before others.
  function mk(n){let v=n,w='s'+n;return{get:()=>{let t=0;for(let i=0;i<40;i++){t+=v;t-=1;t=t*1;t=t+1;t=t-0}return t},set(x){v=x},str:()=>{let t='';for(let i=0;i<3;i++){t=w}return t},fn:(q)=>{let t=0;for(let i=0;i<40;i++){t+=add(v,i)}return t}};function add(a,b){return a+b}}
  const ms=[];for(let i=0;i<50;i++)ms.push(mk(i));for(let r=0;r<200;r++)for(let i=0;i<50;i++){const m=ms[i];eq(m.get(),i*40,'cl');eq(m.fn(),i*40+780,'fn');eq(m.str(),'s'+i,'str')}
  ms[3].set(100);eq(ms[3].get(),4000,'set');ms[4].set('z');eq(typeof ms[4].get(),'number','num');
  for(let r=0;r<300;r++){const m=mk(r);let junk=[];for(let j=0;j<400;j++)junk.push({j,k:[j]});eq(m.get(),r*40,'gc');eq(m.fn(),r*40+780,'gcfn')}
  var ev=1;function outer(src){let in_=0;function inner(){let t=0;for(let i=0;i<60;i++){t=ev;t=t+1;t=t-1}return t}const b=inner();eval(src);return[b,inner()]}
  eq(String(outer('')),'1,1','ev0');eq(String(outer('var ev=7')),'1,7','ev1');eq(String(outer('')),'1,1','ev2');
  function tdz(go){const f=()=>{let t=0;for(let i=0;i<60;i++){t=q;t=t+0}return t};if(go){let e='';try{f()}catch(x){e=x.name}eq(e,'ReferenceError','tdz')}let q=5;eq(f(),5,'tdz2');return f}
  for(let i=0;i<100;i++)tdz(i%2==0);
  return bad.slice(0,5).join('; ')||'all right';
})())X"),
              "all right");
}

// What machine code compares, reads by name where shapes vary, and typeof (b422, b423):
// answered as the interpreter would.
// Small functions done in place at their calls (jit::Inline): the same answers whatever
// comes to them, and whatever function the call meets later.
TEST(Js, HotInline) {
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b)&&bad.length<5)bad.push(m+': '+String(a)+' not '+String(b))}
  function add1(x){return x+1}function sel(a,b){return a<b?a:b}function same(a,b){return a===b}
  function two(a,b){var t=a*2;if(t>10)return t-b;return b}function seven(){return 7}
  function half(x){if(x>3)return;return x}function neg(a){return -a}function rot(x,n){return (x>>>n)|(x<<(32-n))}
  const N=6000;let s=0;
  for(let i=0;i<N;i++)s=add1(s);eq(s,N,'add1');
  for(let i=0;i<N;i++)eq(add1(i%3?i:'s'+i),i%3?i+1:'s'+i+'1','add1 string');
  for(let i=0;i<N;i++)eq(sel(i,N-i),Math.min(i,N-i),'sel');
  for(let i=0;i<N;i++){const a=i&1?'b'+i:'a'+i;eq(sel(a,'c'),a<'c'?a:'c','sel string')}
  const o1={},o2={};for(let i=0;i<N;i++){const m=sel(o1,o2);eq(m===o1||m===o2,true,'sel object')}
  for(let i=0;i<N;i++){eq(same(i,i&~1),(i&1)===0,'same');eq(same('x'+(i&1),'x0'),(i&1)===0,'same string');eq(same(NaN,NaN),false,'NaN')}
  for(let i=0;i<N;i++){const k=i%20;eq(two(k,3),k*2>10?k*2-3:3,'two');eq(two(k),k*2>10?NaN:undefined,'two missing')}
  for(let i=0;i<N;i++)eq(seven(1,2,3),7,'extra arguments');
  for(let i=0;i<N;i++)eq(half(i%6),i%6>3?undefined:i%6,'undefined');
  for(let i=0;i<N;i++)eq(neg(i%2?i:0),i%2?-i:-0,'neg');
  for(let i=0;i<N;i++)eq(rot(i*7919,7),((i*7919)>>>7)|((i*7919)<<25),'rot');
  function make(){return function(x){return x*2}}
  const fs=[add1,make(),make(),add1.bind(null),Math.abs,function(x){return x-1}];
  const ws=[x=>x+1,x=>x*2,x=>x*2,x=>x+1,Math.abs,x=>x-1];
  for(let k=0;k<fs.length;k++){const f=fs[k];for(let i=0;i<N;i++)eq(f(i-5),ws[k](i-5),'site '+k)}
  for(let i=0;i<N;i++){const f=fs[i%6];eq(f(i-5),ws[i%6](i-5),'mixed '+i%6)}
  let r='str';for(let i=0;i<N;i++){r=add1(i);r='s'+r}eq(r,'s'+N,'over a string');
  function outer(x){return add1(x)+add1(x)}s=0;for(let i=0;i<N;i++)s+=outer(i);eq(s,N*(N-1)+2*N,'outer');
  let calls=0;const v={valueOf(){calls++;return 1}};for(let i=0;i<100;i++)add1(v);eq(calls,100,'valueOf');
  return bad.join('; ')||'all right';
})())X"),
              "all right");
}

// Functions done in place that read properties, closure variables and `this` (jit::Inline),
// and properties read by their caches in machine code: right as what they read changes.
TEST(Js, HotInlineReads) {
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b)&&bad.length<5)bad.push(m+': '+String(a)+' not '+String(b))}
  const N=8000;let s,i,k=3;
  function getF(t){return t.f}function getG(t){return t.g}function getK(x){return x+k}function setK(v){k=v}
  function meth(){return this.v}function both(t){return t.a*10+t.b}function lenOf(t){return t.length}
  const o={f:1};s=0;for(i=0;i<N;i++)s+=getF(o);eq(s,N,'own');
  const o2={x:0,f:2};s=0;for(i=0;i<N;i++)s+=getF(o2);eq(s,2*N,'another shape');
  const p={g:5},c=Object.create(p);s=0;for(i=0;i<N;i++)s+=getG(c);eq(s,5*N,'prototype');
  p.g=6;s=0;for(i=0;i<N;i++)s+=getG(c);eq(s,6*N,'prototype changed');
  c.g=7;s=0;for(i=0;i<N;i++)s+=getG(c);eq(s,7*N,'own shadows');
  delete c.g;s=0;for(i=0;i<N;i++)s+=getG(c);eq(s,6*N,'deleted');
  Object.defineProperty(p,'g',{get(){return 8},configurable:true});s=0;for(i=0;i<N;i++)s+=getG(c);eq(s,8*N,'prototype getter');
  let t='';for(i=0;i<100;i++)t=getF({f:'ab'});eq(t,'ab','a string');
  Object.defineProperty(o,'f',{get(){return 3}});s=0;for(i=0;i<N;i++)s+=getF(o);eq(s,3*N,'became a getter');
  s=0;for(i=0;i<N;i++){if(i===N/2)setK(4);s+=getK(0)}eq(s,3*N/2+4*N/2,'closure variable changed');
  k='x';eq(getK(1),'1x','closure variable a string');k=3;
  const m1={v:1,m:meth};s=0;for(i=0;i<N;i++)s+=m1.m();eq(s,N,'method');
  const m2={w:0,v:2,m:meth};s=0;for(i=0;i<N;i++)s+=m2.m();eq(s,2*N,'method, another shape');
  eq(meth.call(5),undefined,'this a number');eq(meth.call({v:9}),9,'call');
  const ab={a:1,b:2};s=0;for(i=0;i<N;i++)s+=both(ab);eq(s,12*N,'two reads');ab.a='q';eq(both(ab),NaN,'NaN');
  const arr=[1,2,3];s=0;for(i=0;i<N;i++)s+=lenOf(arr);eq(s,3*N,'array length');
  s=0;for(i=0;i<N;i++)s+=lenOf('abcd');eq(s,4*N,'string length');
  const ta=new Uint8Array(5);s=0;for(i=0;i<N;i++)s+=lenOf(ta);eq(s,5*N,'typed array length');
  const fr=Object.freeze({f:7});s=0;for(i=0;i<N;i++)s+=getF(fr);eq(s,7*N,'frozen');
  const px=new Proxy({f:1},{get(t,n){return n==='f'?9:t[n]}});s=0;for(i=0;i<N;i++)s+=getF(px);eq(s,9*N,'proxy');
  let calls=0;const g={get f(){calls++;return 1}};for(i=0;i<1000;i++)getF(g);eq(calls,1000,'a getter once each');
  return bad.join('; ')||'all right';
})())X"),
              "all right");
}

// In machine code: truthiness and nullish tests, `in`, reads past an array's end or by
// any key, primitives' methods, getters (b426); each agreeing with the interpreter.
TEST(Js, HotLookups) {
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b)&&bad.length<5)bad.push(m+': '+String(a)+' not '+String(b))}
  const N=6000;let s,i,t;
  function at(o,k){return o[k]}function has(o,k){return k in o}function truth(x){if(x)return 1;return 0}function nul(x){return x??5}
  function getP(o){return o.p}function fix(n){return n.toFixed(1)}
  const sym=Symbol('s'),o={a:1,b:'x',7:'seven'};o[sym]=9;const arr=[1,,3];
  s=0;for(i=0;i<N;i++)s+=at(o,'a');eq(s,N,'by a string');
  for(i=0;i<N;i++)t=at(o,7);eq(t,'seven','by a number');for(i=0;i<N;i++)t=at(o,sym);eq(t,9,'by a symbol');
  for(i=0;i<N;i++)t=at(o,'toString');eq(t,Object.prototype.toString,'from the prototype');
  for(i=0;i<N;i++)t=at(arr,5);eq(t,undefined,'past the end');for(i=0;i<N;i++)t=at(arr,1);eq(t,undefined,'a hole');
  Array.prototype[1]='p1';eq(at(arr,1),'p1','a hole from the prototype');eq(has(arr,1),true,'in, from the prototype');delete Array.prototype[1];
  const px=new Proxy({},{get(t,k){return 'p'+String(k)},has(){return true}});for(i=0;i<1000;i++)t=at(px,'q');eq(t,'pq','proxy');
  for(i=0;i<1000;i++)t=has(px,'q');eq(t,true,'proxy in');
  for(i=0;i<N;i++)t=at(new String('hey'),1);eq(t,'e','String object');
  s=0;for(i=0;i<N;i++){if(has(o,'a'))s++;if(has(o,'zz'))s+=100;if(has(o,sym))s++;if(has(arr,'length'))s++;if(has(arr,1))s+=1000}eq(s,3*N,'in');
  eq(has(o,{toString(){return 'a'}}),true,'in, a key converted');let threw=false;try{has(5,'a')}catch(e){threw=e instanceof TypeError}eq(threw,true,'in a number');
  for(i=0;i<N;i++)t=fix(i+0.25);eq(t,(N-1+0.25).toFixed(1),'a number method');
  let n=0;const g={get p(){return ++n}};s=0;for(i=0;i<N;i++)s+=getP(g);eq(s,N*(N+1)/2,'a getter each time');
  const boom={get p(){throw new RangeError('boom')}};let caught=0;for(i=0;i<300;i++)try{getP(boom)}catch(e){if(e.message==='boom')caught++}eq(caught,300,'a getter throwing');
  const vals=[0,1,'','a',null,undefined,{},[],NaN,-0,Symbol(),0n,1n,true,false];
  s=0;for(i=0;i<N;i++){const v=vals[i%vals.length];if(truth(v)!==(v?1:0))s++;if(!Object.is(nul(v),v??5))s++}eq(s,0,'truthy and nullish');
  return bad.join('; ')||'all right';
})())X"),
              "all right");
}

// In machine code: closures made, object and array literals, arguments.length and
// arguments[k] (b427); and a function with more registers than the stack holds.
TEST(Js, HotMakes) {
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b)&&bad.length<5)bad.push(m+': '+String(a)+' not '+String(b))}
  const N=6000;let s,i,t;
  function adder(k){return function(x){return x+k}}s=0;for(i=0;i<N;i++)s+=adder(i)(1);eq(s,N*(N-1)/2+N,'closures');
  function counter(){let n=0;return{inc(){return ++n},get:()=>n}}const cs=[];for(i=0;i<N;i++){const c=counter();c.inc();c.inc();cs.push(c)}
  s=0;for(i=0;i<N;i++)s+=cs[i].get();eq(s,2*N,'each its own scope');
  function named(){return function fact(n){return n<=1?1:n*fact(n-1)}}s=0;for(i=0;i<N;i++)s+=named()(5);eq(s,120*N,'named function expression');
  function shadow(){const f=function g(){g=1;return typeof g};return f()}for(i=0;i<N;i++)t=shadow();eq(t,'function','its own name kept');
  function alen(){return arguments.length}s=0;for(i=0;i<N;i++)s+=alen(1,2,i);eq(s,3*N,'arguments.length');
  function aat(k){return arguments[k]}s=0;for(i=0;i<N;i++)s+=aat(1,5);eq(s,5*N,'arguments[k]');
  for(i=0;i<N;i++)t=aat(9);eq(t,undefined,'past them');for(i=0;i<N;i++)t=aat(0.5);eq(t,undefined,'not an index');for(i=0;i<N;i++)t=aat('length');eq(t,1,'a string key');
  function made(){const a=arguments;a[0]=9;return arguments[0]+arguments.length}for(i=0;i<N;i++)t=made(1,2);eq(t,11,'once made');
  function lit(i){return{a:i,b:'x',c:[i,,i+1]}}s=0;for(i=0;i<N;i++){const l=lit(i);s+=l.a+l.c.length+(1 in l.c?100:0)+l.c[2]}eq(s,N*(N-1)+3*N+N,'literals');
  function lit2(i){return i%2?{a:1,b:2}:{b:2,a:1}}s='';for(i=0;i<4;i++)s+=Object.keys(lit2(i)).join('');eq(s,'baabbaab','key order');
  function lit3(k){return{a:1,[k]:2,get g(){return 3},...{z:4}}}for(i=0;i<N;i++)t=lit3('q');eq(t.a+t.q+t.g+t.z,10,'computed, getter, spread');
  let src='"use strict";';for(i=0;i<3000;i++)src+='var v'+i+'={k:'+i+'};';src+='const junk=[];for(let q=0;q<2000;q++)junk.push({q});return [v0.k+v2999.k+v1500.k,()=>v7.k];';
  const big=Function(src);const res=big();eq(res[0],4499,'a function of 3000 registers');eq(res[1](),7,'a closure into it');
  return bad.join('; ')||'all right';
})())X"),
              "all right");
}

// #x is its class's alone: not a property anyone else sees, and not another class's #x.
TEST(Js, PrivateMembersArePrivate) {
    const std::string A = "class A { #x = 1; k = 2; #m() { return 3 } static has(o) { return #x in o } static read(o) { return o.#x } "
                          "inc() { return ++this.#x } m() { return this.#m() } bad() { this.#m = 1 } } const a = new A; ";
    EXPECT_EQ(run(A + "JSON.stringify([Object.keys(a), Object.getOwnPropertyNames(a), a, '#x' in a, a['#x']])"), "[[\"k\"],[\"k\"],{\"k\":2},false,null]");
    EXPECT_EQ(run(A + "class B extends A { #x = 10; mine() { return this.#x } } const b = new B; b.inc(); [b.inc(), b.mine(), b.m()].join()"), "3,10,3");
    EXPECT_EQ(run(A + "Object.freeze(a); a.inc(); a.inc()"), "3");
    EXPECT_EQ(run(A + "[A.has(a), A.has({}), A.has(new Proxy(a, {}))].join()"), "true,false,false");
    EXPECT_EQ(run(A + "A.read({})"), "throws: TypeError: can't read private member #x of an object whose class didn't declare it");
    EXPECT_EQ(run(A + "a.bad()"), "throws: TypeError: can't assign to read-only property '#m'");
    // Where the code's been compiled, too.
    EXPECT_EQ(run(A + "let t = 0; for (let i = 0; i < 20000; i++) t += A.read(a); try { A.read({}); } catch (e) { t += e.name } t"), "20000TypeError");
    EXPECT_EQ(run("const M = B => class extends B { #x = 1; x() { return this.#x } }; new (M(M(Object)))().x()"), "1");
    EXPECT_EQ(run("class O { #a = 1; m() { class I { #b = 2; r(o) { return o.#a + this.#b } } return new I().r(this) } } new O().m()"), "3");
    // An eval in the class is in the class.
    EXPECT_EQ(run("class C { #a = 4; b = eval('this.#a + 1'); m() { return eval('(() => this.#a)()') } } const c = new C; [c.b, c.m()].join()"), "5,4");
    EXPECT_EQ(run("class C { #a; m(s) { try { return eval(s) } catch (e) { return e.name } } } new C().m('this.#b')"), "SyntaxError");
    for (const char* bad : {"class C { m() { this.#q } }", "class C { #a; #a }", "class C { #a; m() { delete this.#a } }", "({ #a: 1 })", "class C { #constructor }"})
        EXPECT_NE(run(bad).find("SyntaxError"), std::string::npos) << bad;
}

TEST(Js, ClassesExtendObject) {
    EXPECT_EQ(run("class C extends Object { x() { return 1 } } const c = new C(5); [c instanceof C, c.x(), typeof Object(5)].join()"), "true,1,object");
}

TEST(Js, HotCompare) {
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b))bad.push(m+': '+String(a)+' not '+String(b))}
  const o1={},s1=Symbol('a');
  const vals=[0,-0,1,NaN,'','0','1','a','ab','a'+'b',null,undefined,true,false,o1,{},s1,0n,1n,[],'function',{valueOf(){return 1}}];
  function se(a,b){return a===b}function sn(a,b){return a!==b}function le(a,b){return a==b}function ln(a,b){return a!=b}
  function je(a,b){if(a===b)return 1;return 0}function jn(a,b){if(a!==b)return 1;return 0}
  const want=(f,a,b)=>[a===b,a!==b,a==b,a!=b,a===b?1:0,a!==b?1:0][f];const fs=[se,sn,le,ln,je,jn];
  for(let round=0;round<40;round++)for(let f=0;f<6;f++)for(const a of vals)for(const b of vals)if(fs[f](a,b)!==want(f,a,b)){eq(fs[f](a,b),want(f,a,b),f+' '+String(a)+' '+String(b));round=99}
  function get(t){return t.f}function put(t,v){t.f=t.f&3|v}function ty(t){return typeof t}function no(t){return !t}
  const proto={f:7};class A{constructor(){this.f=1}}class B extends A{constructor(){super();this.b=2}}
  const objs=[{f:1},{a:0,f:2},{b:0,c:0,f:3},new A(),new B(),Object.create(proto),{get f(){return 9}},{},'str'];
  const wants=[1,2,3,1,1,7,9,undefined,undefined];
  for(let i=0;i<9000;i++)if(get(objs[i%9])!==wants[i%9]){eq(get(objs[i%9]),wants[i%9],'get '+i%9);break}
  proto.f=70;eq(get(objs[5]),70,'proto changed');const p2={f:5};for(let i=0;i<3000;i++)get(p2);delete p2.f;eq(get(p2),undefined,'deleted');
  Object.defineProperty(p2,'f',{get(){return 42},configurable:true});eq(get(p2),42,'getter later');
  const ws=[{f:1},{x:1,f:2},{y:1,z:2,f:3}];for(let i=0;i<9000;i++)put(ws[i%3],i&4);eq(ws[0].f,(8997&4)|1&3,'put');
  const ro=Object.freeze({f:1});for(let i=0;i<3000;i++)put(ws[i%3],0);put(ro,4);eq(ro.f,1,'frozen');
  const tv=[0,'',null,undefined,{},()=>1,Symbol(),1n,true],tw=['number','string','object','undefined','object','function','symbol','bigint','boolean'];
  for(let i=0;i<9000;i++){const k=i%9;if(ty(tv[k])!==tw[k]){eq(ty(tv[k]),tw[k],'typeof '+k);break}if(no(tv[k])!==!tv[k]){eq(no(tv[k]),!tv[k],'not '+k);break}}
  let s=ty(1);s+='x';eq(s,'numberx','typeof +=');eq(ty(2),'number','typeof after +=');
  String.prototype.f=3;eq(get('x'),3,'string proto');delete String.prototype.f;
  return bad.slice(0,5).join('; ')||'all right';
})())X"),
              "all right");
}

TEST(Js, HotStringCharacters) {
    // s.charCodeAt(i) and s[i], worked out in the VM (and the JIT's helpers) when hot: the
    // same answers as the built-in and the property lookup, edge by edge, and the usual way
    // once String.prototype.charCodeAt is replaced or the index isn't one.
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b))bad.push(m+': '+String(a)+' not '+String(b))}
  function cc(s,i){return s.charCodeAt(i)}function at(s,i){return s[i]}
  const s='abé→😀z';
  const idx=[0,1,2,3,4,5,6,7,-1,-0,-0.5,1.5,NaN,Infinity,'1',undefined,null,true];
  const want=idx.map(i=>[String.prototype.charCodeAt.call(s,i),s[i]]);
  for(let round=0;round<3000;round++)for(let k=0;k<idx.length;k++){
    if(!Object.is(cc(s,idx[k]),want[k][0])){eq(cc(s,idx[k]),want[k][0],'charCodeAt '+String(idx[k]));round=1e9;break}
    if(!Object.is(at(s,idx[k]),want[k][1])){eq(at(s,idx[k]),want[k][1],'s[] '+String(idx[k]));round=1e9;break}}
  eq(at(s,2),'é','one char');eq(at(s,2)+at(s,2),'éé','cached kept');eq(at(s,3),'→','above 255');
  eq(at('xyz'+'w',3),'w','built');eq(cc('xyz'.slice(1),0),121,'a slice');
  String.prototype[40]='p';eq(at('abc',40),'p','proto index');delete String.prototype[40];eq(at('abc',40),undefined,'gone');
  const orig=String.prototype.charCodeAt;String.prototype.charCodeAt=function(){return 'mine'};
  eq(cc('abc',0),'mine','replaced');String.prototype.charCodeAt=orig;eq(cc('abc',0),97,'restored');
  eq(cc(new String('hi'),1),105,'a String object');eq(String.prototype.charCodeAt.call(12,0),49,'a number');
  let h=5381;const t='.sc{color:red}'.repeat(50);for(let r=t.length;r;)h=33*h^t.charCodeAt(--r);eq(h>>>0,(function(){let e=5381;for(let r=t.length;r;)e=33*e^t.codePointAt(--r);return e>>>0})(),'hash');
  return bad.slice(0,5).join('; ')||'all right';
})())X"), "all right");
}

TEST(Js, HotSameBits) {
    // The JIT's shortcuts for a string moved or loaded into a register already holding it,
    // and for === / == / if (a === b) on the same bits (not both numbers): the answers stay
    // the language's, NaN not equal to itself, a register reused for other strings counted
    // right, string literals the same however often written.
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b))bad.push(m+': '+String(a)+' not '+String(b))}
  const o={},nan=NaN,vals=['abc','abd','',o,{},undefined,null,nan,0,-0,true,Symbol.iterator];
  function f(a,b){let n=0;if(a===b)n|=1;if(a!==b)n|=2;if(a==b)n|=4;if(a!=b)n|=8;const s=a===b,l=a==b;return n|(s?16:0)|(l?32:0)}
  const want=(a,b)=>(a===b?1:0)|(a!==b?2:0)|(a==b?4:0)|(a!=b?8:0)|(a===b?16:0)|(a==b?32:0);
  for(let round=0;round<2000;round++)for(const a of vals)for(const b of vals){const w=want(a,b);if(f(a,b)!==w){eq(f(a,b),w,String(a)+' vs '+String(b));round=1e9}}
  function lit(t){let n=0,x;for(let i=0;i<t.length;i++){x=i%3?'abc':'xyz';if(x==='abc')n++;else if(x!=='xyz')n+=100}return n}
  for(let i=0;i<300;i++)if(lit('.'.repeat(30))!==20){eq(lit('.'.repeat(30)),20,'literals');break}
  function mov(t){let a='p',b,c=0;for(let i=0;i<t;i++){b=a;if(i%5===0)a=a+'q';if(b.length>c)c=b.length}return c}
  eq(mov(5000),1001,'moves');
  function self(){let x=NaN,y=x,z=o,w=o;return [x===y,x==y,z===w,z==w,z!==w].join()}
  for(let i=0;i<3000;i++)self();eq(self(),'false,false,true,true,false','self');
  return bad.slice(0,5).join('; ')||'all right';
})())X"), "all right");
}

// === of two values that aren't the same bits, answered in place unless both are strings or
// BigInts: right for each pair of kinds, by which of them are the same (`g`, not by === itself).
TEST(Js, HotUnequalKinds) {
    EXPECT_EQ(run(R"X((function () {
  const o={},y=Symbol(),f=()=>1,long='x'.repeat(40);
  const v=[[undefined,1],[null,2],[true,3],[false,4],[0,5],[-0,5],[NaN,-1],[NaN,-2],[1,6],[1.5,7],['',8],['ab'+String(1),9],['ab'+String(1),9],['zz',10],
    [o,11],[{},12],[[],13],[y,14],[Symbol(),15],[10n,16],[BigInt('10'),16],[11n,17],[f,18],[long,19],['x'.repeat(39)+'x',19],['1',20]];
  function eq(a,b){let r=0;for(let i=0;i<4;i++){const t=a===b;if(t)r|=1;if(a===b)r|=2;if(a!==b)r|=4;const u=a!==b;if(u)r|=8;let n=0;while(a===b&&n<1)n++;if(n)r|=16}return r}
  for(let k=0;k<3000;k++){eq(k,o);eq('a',k);eq(o,o);eq(o,null)}
  const bad=[];
  for(let i=0;i<v.length;i++)for(let j=0;j<v.length;j++){const same=Object.is(v[i][1],v[j][1])&&v[i][1]>0;if(eq(v[i][0],v[j][0])!==(same?19:12))bad.push(i+','+j)}
  return bad.slice(0,8).join('; ')||'all right';
})())X"), "all right");
}

// A loop with a throw or a return in it is compiled too (React's all have an `if (x ===
// null) throw Error(...)`): leaving it by either, with what it had done by then, and going
// into it again after.
TEST(Js, HotLoopsLeft) {
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b))bad.push(m+': '+String(a)+' not '+String(b))}
  function list(n){let l=null;for(let i=n;i>0;i--)l={v:i,next:l};return l}
  const at={n:0,sum:0};
  function walk(l,stop,ret){let sum=0;for(;l!==null;){if(l.v===stop)throw Error('at '+l.v+' '+sum);if(l.v===ret)return 'r'+sum;sum+=l.v;at.n=l.v;at.sum=sum;l=l.next}return sum}
  const l=list(200);
  for(let k=0;k<200;k++)eq(walk(l,-1,-1),20100,'whole');
  for(let k=1;k<=200;k+=7){
    let m='none';try{walk(l,k,-1)}catch(e){m=e.message}eq(m,'at '+k+' '+k*(k-1)/2,'thrown');eq(at.sum,k===1?20100:k*(k-1)/2,'done by then');
    eq(walk(l,-1,k),'r'+k*(k-1)/2,'returned');eq(walk(l,-1,-1),20100,'again');
  }
  function inner(a){let c=0;for(let i=0;i<a.length;i++){try{for(let j=0;;j++){if(j>a[i])throw j;c++}}catch(e){c+=e*1000}finally{c+=1}}return c}
  const xs=[];for(let i=0;i<60;i++)xs.push(i);let want=0;for(const x of xs)want+=x+1+(x+1)*1000+1;
  for(let k=0;k<50;k++)eq(inner(xs),want,'caught inside');
  function none(l){while(true){if(l===null)return;l=l.next}}
  for(let k=0;k<50;k++)eq(none(l),undefined,'undefined');
  return bad.slice(0,5).join('; ')||'all right';
})())X"), "all right");
}

// What a loop's variables hold is guessed from the turns before (whole numbers, numbers) and
// checked on the way in: anything else there, or from the middle on, gives what it always
// did, in the loop's first turn and in the hundredth. (The answers: node's.)
TEST(Js, HotLoopsGuessed) {
    EXPECT_EQ(run(R"X((function () {
  const S=v=>Object.is(v,-0)?'-0':typeof v==='bigint'?v+'n':Array.isArray(v)?v.map(S).join():String(v),out=[];
  const go=(f,...sets)=>{for(const a of sets){let r;try{for(let k=0;k<40;k++)r=f(...a)}catch(e){r=e.name}out.push(S(r))}out.push('|')};
  const odd=[-0,NaN,1.5,2147483648,-2147483649,'7','x',undefined,null,5n,{valueOf(){return 5n}}];
  const hash=(a,b,n)=>{let x=a,y=b;for(let i=0;i<n;i++){const t=x&y^i;x=y;y=t+x|0}return[x,y]};
  go(hash,[1,2,9],...odd.map(v=>[v,3,2]),...odd.map(v=>[4,v,1]),...odd.map(v=>[v,1,0]),[5,6,100]);
  const half=(a,n)=>{let s=a;for(let i=0;i<n;i++)s=s*0.5+i;return s};go(half,...odd.map(v=>[v,3]));
  const plus=(a,n)=>{let s=a;for(let i=0;i<n;i++)s=s+i;return s};go(plus,...odd.map(v=>[v,3]));
  const swap=(a,b,n)=>{for(let i=0;i<n;i++){const t=a;a=b;b=t}return[a,b]};go(swap,[1,2,5],['a',2,5],[-0,NaN,3]);
  const up=a=>{let n=0,i=a;for(;i<2147483647;i++){n++;if(n>50)break}return[i,n]};go(up,[2147483600],[2147483640],[-0],[0.5]);
  const el=(A,n)=>{let s=0;for(let i=0;i<n;i++){const v=A[i&3];s=(s^v)+A[(i+1)&3]*2-A[(i+2)&3]}return s};
  go(el,[[1,2,3,4],20],[[1.5,NaN,-0,Infinity],20],[[1,,3,4],20],[[1,'2',3,4],20],[[1n,2n,3n,4n],20],[[4294967295,2147483648,1e15,5],20]);
  const inf=(a,b,n)=>{let s=a,t=b;for(let i=0;i<n;i++){s=s+t;t=t-s;s=i-s}return[s,t]};go(inf,[Infinity,-Infinity,5],[1e308,1e308,9],[NaN,1,3]);
  const mid=(n,at,w)=>{let x=0,y=0;for(let i=0;i<n;i++){y=x+1;x=y^i;if(i===at)x=w}return[x,y]};go(mid,[9,4,'s'],[9,8,'s'],[9,8,-0],[9,4,undefined],[9,4,3n],[200,150,'t']);
  const tdz=n=>{let r=0;for(let i=0;i<n;i++){if(i===5)r+=z;let z=i;r+=z}return r};go(tdz,[4],[7]);
  return out.join(' ');
})())X"), "39,54 3,5 3,5 4,5 3,5 6,9 6,9 3,5 3,5 3,5 TypeError TypeError -0,0 NaN,0 1.5,1 2147483648,-2147483648 -2147483649,-2147483645 7,47 x,0 undefined,0 null,0 TypeError TypeError -0,1 NaN,1 1.5,1 2147483648,1 -2147483649,1 7,1 x,1 undefined,1 null,1 5n,1 [object Object],1 140854215,279529069 | 2.5 NaN 2.6875 268435458.5 -268435453.625 3.375 NaN NaN 2.5 TypeError TypeError | 3 NaN 4.5 2147483651 -2147483646 7012 x012 NaN 3 TypeError TypeError | 2,1 2,a NaN,-0 | 2147483647,47 2147483647,7 50,51 50.5,51 | 44 NaN NaN 44 TypeError 4302897150 | NaN,NaN NaN,NaN NaN,NaN | 15,7 s,9 -0,9 15,7 TypeError 311,496 | 6 ReferenceError |");
}

// for-in, for-of over an array and instanceof stay in machine code where nothing has to be
// called; everything else goes the long way with the same answers. A name removed while
// for-in runs is passed over. Whole numbers as text, and toFixed's halves.
TEST(Js, HotForLoops) {
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b))bad.push(m+': '+String(a)+' not '+String(b))}
  // for-in in hot code: plain objects, then everything else by the long way.
  function names(o){let s='';for(const k in o)s+=k+',';return s}
  function count(o){let c=0;for(var k in o){if(k==='stop')break;c++}return c}
  const plain={a:1,b:2,c:3};class K{constructor(){this.own=1}method(){}}const inh=Object.create({up:1,a:0});inh.a=1;inh.z=2;
  const hid={shown:1};Object.defineProperty(hid,'hidden',{value:1,enumerable:false});
  for(let k=0;k<3000;k++){eq(names(plain),'a,b,c,','plain');eq(names(new K),'own,','class');eq(names(inh),'a,z,up,','inherited, once');eq(names(hid),'shown,','hidden');
    eq(names([7,8]),'0,1,','array');eq(names('ab'),'0,1,','text');eq(names(null)+names(undefined)+names(5),'','nothing');eq(names({2:1,b:1,1:1}),'1,2,b,','indexes first');
    eq(count({x:1,stop:1,y:1}),1,'break');eq(names(function(){}),'','function')}
  const grow={a:1,b:2};let seen='';for(const k in grow){seen+=k;grow['n'+k]=1;delete grow.b}eq(seen,'a','changed while listed');
  const px=new Proxy({p:1,q:2},{ownKeys(){return['q','p']},getOwnPropertyDescriptor(t,k){return{value:1,enumerable:true,configurable:true}}});eq(names(px),'q,p,','proxy');
  let nest='';for(const i in plain)for(const j in {x:1,y:2})nest+=i+j;eq(nest,'axaybxbycxcy','nested');
  // instanceof.
  function A(){}function B(){}B.prototype=Object.create(A.prototype);class C extends B{}const bound=A.bind(null);
  const even={[Symbol.hasInstance](v){return v%2===0}};function own(){}Object.defineProperty(own,Symbol.hasInstance,{value:()=>true});
  const is=(v,f)=>v instanceof f;
  for(let k=0;k<3000;k++){eq(is(new A,A),true,'A');eq(is(new C,A),true,'C is A');eq(is(new A,B),false,'A not B');eq(is(1,A)||is(null,A)||is('s',A),false,'not objects');
    eq(is({},Object),true,'Object');eq(is([],Array)&&is([],Object),true,'Array');eq(is(Object.create(null),Object),false,'no prototype');eq(is(()=>1,Function),true,'Function');
    eq(is(new A,bound),true,'bound');eq(is(4,even),true,'its own test');eq(is(3,even),false,'its own test, no');eq(is(1,own),true,'defined on the function');
    eq(is(new Proxy(new A,{}),A),true,'proxy');eq(is(new Error('x'),Error),true,'Error')}
  let err='';try{is({}, {})}catch(e){err=e.name}eq(err,'TypeError','not callable');err='';try{is({},5)}catch(e){err=e.name}eq(err,'TypeError','not an object');
  function P(){}const p1=new P;P.prototype={};eq(is(p1,P),false,'prototype replaced');eq(is(new P,P),true,'and the new one');
  function Q(){}Q.prototype=3;err='';try{is({},Q)}catch(e){err=e.name}eq(err,'TypeError','prototype not an object');eq(is(1,Q),false,'checked after the value');
  const gp=new Proxy(function(){}, {get(t,k){return k===Symbol.hasInstance?()=>true:t[k]}});eq(is(1,gp),true,'proxy function');
  // for-of over arrays in hot code, and everything else.
  function sum(l){let s=0;for(const x of l)s+=x;return s}
  function first(l,w){for(const x of l)if(x===w)return 'found';return 'none'}
  function text(l){let s='';for(const x of l)s+=String(x)+';';return s}
  const arr=[1,2,3,4];
  for(let k=0;k<3000;k++){eq(sum(arr),10,'sum');eq(sum([]),0,'empty');eq(first(arr,3),'found','return inside');eq(first(arr,9),'none','to the end');
    eq(text([1,,3]),'1;undefined;3;','hole');eq(text('a\ud83d\ude00'),'a;\ud83d\ude00;','text');eq(sum(new Set([1,2,2,3])),6,'set');eq(text(new Map([[1,2]])),'1,2;','map')}
  const g=[1,2,3];let seenG='';for(const x of g){seenG+=x;if(x===1)g.push(9);if(x===2)g.length=3}eq(seenG,'123','changed while read');
  let closed=0;const it={[Symbol.iterator](){let i=0;return{next(){return{value:i++,done:i>5}},return(){closed++;return{}}}}};
  eq(first(it,2),'found','iterable');eq(closed,1,'closed');eq(sum(it),10,'to its end');eq(closed,1,'not closed again');
  const mine=[1,2];mine[Symbol.iterator]=function*(){yield 5};eq(sum(mine),5,'its own iterator');
  const was=Array.prototype[Symbol.iterator];Array.prototype[Symbol.iterator]=function*(){yield 7};const patched=sum([1,2]);Array.prototype[Symbol.iterator]=was;eq(patched,7,'patched');eq(sum([1,2]),3,'restored');
  err='';try{sum(null)}catch(e){err=e.name}eq(err,'TypeError','null');err='';try{sum({})}catch(e){err=e.name}eq(err,'TypeError','not iterable');
  let thrown='';try{for(const x of arr){if(x===2)throw new Error('mid')}}catch(e){thrown=e.message}eq(thrown,'mid','thrown inside');
  let lab='';outer:for(const x of arr){for(const y of arr){if(y===2)continue outer;if(x===3)break outer;lab+=x+''+y+' '}}eq(lab,'11 21 ','labels');
  function* gen(){yield 1;yield 2}eq(sum(gen()),3,'generator');
  // Whole numbers as text.
  const nums=[0,-0,1,-1,9,10,99,100,12345,-12345,4294967295,4294967296,-2147483648,9007199254740991,-9007199254740991,9007199254740992,1e15,1e16,1e20,1e21,-1e21,0.5,-0.5,1.5,123456789012345680000,NaN,Infinity,-Infinity];
  const texts=['0','0','1','-1','9','10','99','100','12345','-12345','4294967295','4294967296','-2147483648','9007199254740991','-9007199254740991','9007199254740992','1000000000000000','10000000000000000','100000000000000000000','1e+21','-1e+21','0.5','-0.5','1.5','123456789012345680000','NaN','Infinity','-Infinity'];
  for(let i=0;i<nums.length;i++){eq(String(nums[i]),texts[i],'String');eq(''+nums[i],texts[i],'added');eq(`${nums[i]}`,texts[i],'template');eq(nums[i].toString(),texts[i],'toString')}
  eq((255).toString(16)+(-255).toString(2)+(7).toFixed(2),'ff-111111117.00','other bases');const ko={};ko[10]=1;ko[-1]=1;ko[1e21]=1;eq(Object.keys(ko).join(),'10,-1,1e+21','as keys');
  // toFixed: an exact half goes up, a small negative number keeps its sign.
  eq([0.5,-0.5,1.5,2.5,-2.5,99.5,1234567.5].map(x=>x.toFixed(0)).join(),'1,-1,2,3,-3,100,1234568','halves');
  eq([0.125,0.375,1.005,8.345,2.675,0.25].map(x=>x.toFixed(2)).join(),'0.13,0.38,1.00,8.35,2.67,0.25','two places');
  eq((-0.000005).toFixed(2)+(-0).toFixed(1)+(0.000005).toFixed(5)+(1e21).toFixed(2),'-0.000.00.000011e+21','small ones');
  return bad.slice(0,6).join('; ')||'all right';
})())X"), "all right");
}

// Small functions that set a property are done in place in their callers, like those that
// only read: the set made once, however the call goes on. typeof compared with a name is
// one instruction, with no string made.
TEST(Js, HotSmallCalls) {
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b))bad.push(m+': '+String(a)+' not '+String(b))}
  const inc=function(e){e.n=e.n+1},flag=function(e){e.flags|=4},put=function(e,t){e.v=t},ref=function(e,t){t=t.props.ref,e.ref=t===void 0?null:t};
  const both=function(e,t){e.a=t;e.b=t+1},after=function(e,t){e.v=t;return e.name},last=function(e,t){e.v=t;return t};
  function run(o,n){for(let i=0;i<n;i++){inc(o);flag(o);put(o,i);ref(o,o);both(o,i)}return o}
  const mk=()=>({n:0,flags:0,v:0,ref:1,props:{ref:undefined},a:0,b:0,name:'nm'});
  const a=run(mk(),40000);eq(a.n,40000,'counted');eq(a.flags,4,'flag');eq(a.v,39999,'put');eq(a.ref,null,'ref');eq(a.a+a.b,79999,'both');
  // Other shapes, in turn, at the same calls.
  const b=mk();b.extra=1;const c={v:0,n:0,flags:1,props:{ref:c1=>c1},ref:0,a:0,b:0};
  for(let k=0;k<300;k++){run(a,7);run(b,7);run(c,7)}
  eq(a.n,42100,'a');eq(b.n,2100,'b');eq(c.n,2100,'c');eq(c.flags,5,'c flags');eq(typeof c.ref,'function','c ref');
  // Text where numbers were: the value there, and the value put.
  const s=mk();s.n='x';for(let i=0;i<5;i++)inc(s);eq(s.n,'x11111','text added to');
  const t=mk();for(let i=0;i<3000;i++)put(t,i%2?'odd':i);eq(t.v,'odd','text put');put(t,5);eq(t.v,5,'over text');
  // A setter, a read-only one, a frozen object, one further up.
  let sets=0;const acc={get n(){return 1},set n(x){sets+=x},flags:0,v:0,ref:0,props:{},a:0,b:0};for(let i=0;i<3000;i++)inc(acc);eq(sets,6000,'setter');
  const ro=mk();Object.defineProperty(ro,'n',{value:7,writable:false});for(let i=0;i<3000;i++)inc(ro);eq(ro.n,7,'read-only');
  let err='';const strict=function(e){'use strict';e.n=e.n+1};try{for(let i=0;i<3000;i++)strict(ro)}catch(e){err=e.name}eq(err,'TypeError','read-only, strict');
  const fr=Object.freeze(mk());for(let i=0;i<3000;i++){inc(fr);put(fr,i)}eq(fr.n+fr.v,0,'frozen');
  const up=Object.create(mk());for(let i=0;i<3000;i++)inc(up);eq(up.n,3000,'from its prototype');eq(Object.getPrototypeOf(up).n,0,'which is left');
  // Its shape changed between the read and the write, and in a getter.
  let turn=0;const sly={get n(){if(++turn===2500)delete this.gone;return 1},gone:1,flags:0};for(let i=0;i<3000;i++)flag(sly);eq(sly.flags,4,'changed on the way');
  for(let i=0;i<3000;i++){const o=mk();eq(after(o,i),'nm','text returned');eq(o.v,i,'set once');eq(last(o,i),i,'number returned')}
  const cnt={v:0,get name(){this.hits=(this.hits||0)+1;return 'g'}};for(let i=0;i<3000;i++)after(cnt,i);eq(cnt.hits,3000,'getter once a call');
  let e2='';try{for(let i=0;i<3000;i++)inc(i===2999?null:a)}catch(e){e2=e.name}eq(e2,'TypeError','null');
  // typeof compared, each kind, in small functions and conditions.
  const vals=[undefined,null,true,1,'s',Symbol(),10n,function(){},()=>1,{},[],new Proxy({},{}),new Proxy(function(){},{}),class{},/x/,NaN];
  const want=['undefined','object','boolean','number','string','symbol','bigint','function','function','object','object','object','function','function','object','number'];
  const isF=v=>typeof v==='function',isO=v=>typeof v==`object`&&v!==null,notS=v=>'string'!=typeof v,isU=v=>typeof v=='undefined',isN=v=>typeof v===`number`,isB=v=>typeof v!=='boolean',isY=v=>typeof v==='symbol',isG=v=>typeof v==='bigint';
  for(let k=0;k<2500;k++)for(let i=0;i<vals.length;i++){const v=vals[i],w=want[i];
    if(isF(v)!==(w==='function')||isO(v)!==(w==='object'&&v!==null)||notS(v)!==(w!=='string')||isU(v)!==(w==='undefined')||isN(v)!==(w==='number')||isB(v)!==(w!=='boolean')||isY(v)!==(w==='symbol')||isG(v)!==(w==='bigint')){bad.push('typeof '+i+' at '+k);k=1e9;break}
    let c='';if(typeof v==='function')c='function';else if(typeof v!=='object')c=typeof v;else c='object';if(c!==w){bad.push('condition '+i);k=1e9;break}}
  eq(typeof nowhere==='undefined',true,'a name that is not there');eq(typeof nowhere!=`undefined`,false,'nor');
  let order='';const side=v=>typeof (order+=v,v)==='number';side(1);side('x');eq(order,'1x','its operand once');
  eq(typeof typeof 1==='string',true,'typeof typeof');eq(typeof 1==='Number',false,'another name');
  return bad.slice(0,6).join('; ')||'all right';
})())X"), "all right");
}

// `[a, b] = pair` of a plain array takes its items straight; anything else, or an array
// whose iterator isn't the usual one, goes by the iterator as before. Text compared with
// < in hot code, a `let` holding text read there, and objects copied at once ({...o},
// Object.assign, entries and values) where they hold plain values only.
TEST(Js, HotPairsAndCopies) {
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b))bad.push(m+': '+String(a)+' not '+String(b))}
  const state=v=>[v,'set'+v];
  function pair(v){const [a,b]=state(v);return a+b}
  function more(p){let [a,b=5,,d='x',e=null]=p;return [a,b,d,e].join()}
  function any(p){var [a,b]=p;return a+'|'+b}
  for(let k=0;k<300;k++){eq(pair(k),k+'set'+k,'pair');eq(more([1,2,3,4,5]),'1,2,4,5','five');eq(more([1]),'1,5,x,','defaults');eq(more([,undefined,,undefined,undefined]),',5,x,','holes')}
  eq(any('xy'),'x|y','text');eq(any(new Set([7,8,9])),'7|8','set');eq(any((function*(){yield 1})()),'1|undefined','generator');
  let closed=0;const it={[Symbol.iterator](){let i=0;return{next(){return{value:i++,done:false}},return(){closed++;return{}}}}};
  eq(any(it),'0|1','iterable');eq(closed,1,'closed');
  let err='';try{any(null)}catch(e){err=e.name}eq(err,'TypeError','null');err='';try{any({})}catch(e){err=e.name}eq(err,'TypeError','object');
  const own=[1,2];own[Symbol.iterator]=function*(){yield 'a';yield 'b'};eq(any(own),'a|b','its own iterator');
  class Mine extends Array{*[Symbol.iterator](){yield 'm'}}eq(any(Mine.from([1,2])),'m|undefined','subclass');
  const was=Array.prototype[Symbol.iterator];Array.prototype[Symbol.iterator]=function*(){yield 'p'};const patched=any([1,2]);Array.prototype[Symbol.iterator]=was;
  eq(patched,'p|undefined','patched');eq(any([1,2]),'1|2','restored');
  function order(a,b){return (a<b)+' '+(a>b)+' '+(a<=b)+' '+(a>=b)}
  function sorted(l){const r=l.slice();for(let i=1;i<r.length;i++)for(let j=i;j>0&&r[j]<r[j-1];j--){const t=r[j];r[j]=r[j-1];r[j-1]=t}return r.join()}
  for(let k=0;k<300;k++){eq(order('ab','b'),'true false true false','text');eq(order('b','b'),'false false true true','same');eq(order(2,10),'true false true false','numbers');
    eq(sorted(['pear','Apple','apple','fig','','\ud83d\ude00','\uffff']),',Apple,apple,fig,pear,\ud83d\ude00,\uffff','sorted')}
  eq(order('2','10'),'false true false true','digits as text');eq(order('2',10),'true false true false','text and number');eq(order('a',1),'false false false false','not a number');
  eq(order({valueOf(){return 3}},'4'),'true false true false','object');
  function held(n){let s='q',t=s;for(let i=0;i<n;i++){let u=t;t=u+(i%10);if(t.length>6)t=s}return t}
  for(let k=0;k<50;k++)eq(held(25),'q4','held');
  function early(f){try{return f()}catch(e){return e.name}}
  eq(early(()=>{for(let i=0;i<300;i++){if(i===299){x;}}let x='late';return x}),'ReferenceError','before its let');
  const base={a:1,b:'two',c:null,d:undefined};
  function copy(o,i){return {...o,e:i}}
  for(let k=0;k<300;k++){const c=copy(base,k);eq(Object.keys(c).join(),'a,b,c,d,e','keys');eq(c.b+c.e,'two'+k,'values')}
  const c1=copy(base,1);c1.a=9;eq(base.a,1,'a copy');
  let got=0;const odd={x:1,get y(){got++;return 2},[Symbol.for('s')]:3,5:'five'};Object.defineProperty(odd,'hid',{value:1,enumerable:false});
  const c2={...odd};eq(Object.keys(c2).join(),'5,x,y','indexes first, hidden left');eq(c2.y,2,'by its getter');eq(got,1,'once');eq(c2[Symbol.for('s')],3,'symbol');
  eq(Object.getOwnPropertyDescriptor(c2,'y').get,undefined,'a value now');
  const fixed=Object.freeze({p:1,q:2});const c3={...fixed};c3.p=5;eq(c3.p,5,'not frozen');eq(Object.isFrozen(c3),false,'nor said to be');
  const over={a:0,...base,a:7,...{b:'last'}};eq(over.a+over.b,'7last','in order');eq(Object.keys(over).join(),'a,b,c,d','their first places');
  eq(Object.keys({...'ab',...[9],...null,...undefined,...5}).join(),'0,1','text and arrays');
  function Made(){this.k=1}Made.prototype.inherited=2;eq(Object.keys({...new Made}).join(),'k','own only');eq(Object.getPrototypeOf({...new Made}),Object.prototype,'plain');
  const t=Object.assign({z:0},base,{z:5});eq(Object.keys(t).join()+t.z,'z,a,b,c,d5','assign');
  let set=0;const proto={set a(v){set=v}};const child=Object.create(proto);Object.assign(child,base);eq(set,1,'inherited setter');eq(Object.keys(child).join(),'b,c,d','not its own');
  const ro=Object.freeze({a:0});err='';try{(function(){'use strict';Object.assign(ro,base)})()}catch(e){err=e.name}eq(err,'TypeError','read-only');
  const named=Object.assign({},{toString:1,__proto__:null,valueOf:2});eq(typeof named.toString+Object.keys(named).join(),'numbertoString,valueOf','named as inherited ones');
  eq(Object.assign(base,base),base,'itself');eq(Object.keys(base).join(),'a,b,c,d','unchanged');
  eq(JSON.stringify(Object.entries(odd)),'[["5","five"],["x",1],["y",2]]','entries');eq(got,2,'getter again');
  eq(JSON.stringify(Object.entries(base)),'[["a",1],["b","two"],["c",null],["d",null]]','plain entries');eq(Object.values(base).length+String(Object.values(fixed)),'41,2','values');
  eq(Object.values(odd).join(),'five,1,2','values in order');
  return bad.slice(0,6).join('; ')||'all right';
})())X"), "all right");
}

// Text in backquotes: with nothing filled in, a string (but no directive, and a tag's
// still a template); with something, in hot code too, whatever it is.
TEST(Js, HotTemplates) {
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b))bad.push(m+': '+String(a)+' not '+String(b))}
  function kind(e){switch(typeof e){case`string`:return`s`;case`number`:return`n`;case`object`:return e===null?`null`:`o`}return`other`}
  function fill(a,b){let r=``;for(let i=0;i<20;i++)r=`${a}-${i}:${b}|`;return r}
  let calls=0;const odd={toString(){calls++;return 'odd'}};
  for(let k=0;k<300;k++){
    eq(kind(`x`)+kind(1)+kind(null)+kind({})+kind(void 0),'snnulloother','kinds');
    eq(fill('p',k),'p-19:'+k+'|','number');eq(fill(null,undefined),'null-19:undefined|','null');eq(fill(true,-0.5),'true-19:-0.5|','others');eq(fill(10n,''),'10-19:|','bigint');
  }
  eq(fill(odd,1),'odd-19:1|','object');eq(calls,20,'once each');
  let err='';try{fill(Symbol('s'),1)}catch(e){err=e.name}eq(err,'TypeError','symbol');
  eq((function(){`use strict`;return this===undefined})(),false,'no directive');
  const tag=(s,...v)=>s.raw[0]+s.length+v.length;eq(tag`a\n`,'a\\n10','tag');eq(`a\n`.length,2,'escape');eq(`l
m`,'l\nm','lines');
  eq(`abc`.length+`abc`[1],'3b','of it');eq({[`k`]:1}.k,1,'key');eq(typeof `a`===`string`,true,'typeof');
  return bad.slice(0,5).join('; ')||'all right';
})())X"), "all right");
}

// Whole numbers worked out are kept in machine registers, not written to the function's
// till something wants them there: a call, a branch, a way out of the machine code with
// several under way. And places counted from a loop's counter, whole or not.
TEST(Js, HotResultsNotYetWritten) {
    EXPECT_EQ(run(R"X((function () {
  const bad=[];function eq(a,b,m){if(!Object.is(a,b))bad.push(m+': '+String(a)+' not '+String(b))}
  let seen=0;function take(a,b,c){seen=(seen^a^b^c)|0;return a+b+c}
  function many(x,k){let a=0,b=0,c=0,d=0,e=0,f=0,g=0,h=0;
    for(let i=0;i<30;i++){a=x^i;b=a<<3;c=b>>>1;d=c&255;e=d|a;f=e^b;g=f>>2;h=g^c;if(i===k)h=take(a,b,c)-(d+e+f+g);x=(h^a^b^c^d^e^f^g)|0}
    return [a,b,c,d,e,f,g,h,x].join()}
  const js=(x,k)=>{let v=[0,0,0,0,0,0,0,0];for(let i=0;i<30;i++){v[0]=x^i;v[1]=v[0]<<3;v[2]=v[1]>>>1;v[3]=v[2]&255;v[4]=v[3]|v[0];v[5]=v[4]^v[1];v[6]=v[5]>>2;v[7]=v[6]^v[2];
    if(i===k)v[7]=v[0]+v[1]+v[2]-(v[3]+v[4]+v[5]+v[6]);x=v.reduce((p,q)=>p^q)|0}return v.concat(x).join()};
  for(let k=0;k<60;k++)eq(many(k*77777,k%31),js(k*77777,k%31),'many '+k);
  function out(a,x){let p=0,q=0;for(let i=0;i<20;i++){p=(x^i)|0;q=p>>>3;x=(a[i]+q)^p}return p+' '+q+' '+x}
  const nums=[];for(let i=0;i<20;i++)nums.push(i*3);
  const want=out(nums,5);for(let k=0;k<200;k++)eq(out(nums,5),want,'numbers');
  const odd=nums.slice();odd[7]='21';odd[11]=undefined;odd[13]={valueOf(){return 39}};odd[15]=45.5;
  const first=out(odd,5);for(let k=0;k<200;k++)eq(out(odd,5),first,'others');
  function str(s,x){let t=s;for(let i=0;i<20;i++){const y=(x^i)<<1;t=i%2?s+y:y;x=y^3}return t}
  const s0=str('v',9);for(let k=0;k<200;k++)eq(str('v',9),s0,'string');
  function back(a,from){let s=0;for(let i=from;i<20;i++){const v=a[i-1];s+=v===undefined?1000:v;a[i-0]=a[i-1]}return s}
  for(let k=0;k<200;k++)eq(back(nums.slice(),1),0,'back');
  eq(back(nums.slice(),0),20000,'before the first');eq(back(nums.slice(),-0),20000,'-0');eq(back(nums.slice(),0.5),20000,'between');
  function zero(i,a){let r=0;for(let k=0;k<20;k++){r=a[i-0];if(r!==undefined)r=1/i}return r}
  for(let k=0;k<200;k++)eq(zero(2,nums),0.5,'halves');eq(zero(-0,nums),-Infinity,'-0 kept');eq(zero(0,nums),Infinity,'0');
  return bad.slice(0,5).join('; ')||'all right';
})())X"), "all right");
}

// \p{Pattern_Syntax} and \p{Pattern_White_Space}: formatjs's ICU message parser reads an
// argument's name with [^\p{White_Space}\p{Pattern_Syntax}]* (matching nothing, it read
// "domain}" for {domain}, and joinmastodon.org showed "Join {domain}").
TEST(Js, PatternSyntaxProperties) {
    EXPECT_EQ(run("const r = new RegExp('([^\\\\p{White_Space}\\\\p{Pattern_Syntax}]*)', 'yu'); r.lastIndex = 6;"
                  "[r.exec('Join {domain}')[1], /\\p{Pattern_Syntax}/u.test('{'), /\\p{Pattern_Syntax}/u.test('a'),"
                  " /\\p{Pat_Syn}/u.test('\\u2190'), /\\p{Pattern_White_Space}/u.test('\\u200E'), /\\p{Pattern_White_Space}/u.test('\\u00A0')].join()"),
              "domain,true,false,true,true,false");
}

// Groups in groups, each looking like an arrow's parameters until its end: read in no
// time, not twice as long for every level (an ad's script on arstechnica.com took
// gigabytes). And what a failed try made leaves nothing behind.
TEST(Js, NestedGroupsAreReadOnce) {
    std::string nested = "7";
    for (int i = 0; i < 60; ++i) nested = "(v = 4 / 2, w = " + nested + ")";
    EXPECT_EQ(run("var v, w; " + nested), "7");
    EXPECT_EQ(run("var v, w; (v = 4 / 2, w = (a = 6 / 2, b = (c = 4 / 2) => c + 1) => a + b(), w())"), "6");
    EXPECT_EQ(run("var v, f, g; (v = 4 / 2, f = function () { var q = 1; return q }, "
                  "g = function () { var q = 3, r = 2; { let s = 1; r += s } return q + r }, f() + g())"), "7");
    EXPECT_EQ(run("var q = 'out', f, g; (f = function () { { var q = 4 / 2 } return q }, "
                  "g = function () { return q }, f() + g())"), "2out");
    EXPECT_EQ(run("async function f() { return (x = 4 / 2, await (y = 6 / 2, y + x)) } var x, y, r; f().then(v => r = v); 1"), "1");
    EXPECT_EQ(run("function* g() { (x = 4 / 2, yield (y = 6 / 2, x + y)) } var x, y; g().next().value"), "5");
    EXPECT_EQ(run("var x, async = (a, b) => a + '|' + b(); async(x = 4 / 2, (await) => await + 1)"), "2|NaN");
}

// A function's body is let go once read, and read again when it's first called: it has to
// come back the same, wherever it is.
TEST(Js, BodiesReadAgain) {
    const std::string pad = "'" + std::string(400, '-') + "';";   // (short ones are kept)
    EXPECT_EQ(run("function f(a, b = 2) { var c = 3; " + pad + " function g() { return a + b + c } return g() } f(1) + f(1, 1)"), "11");
    EXPECT_EQ(run("function f() { " + pad + " function g() { " + pad + " x++; return () => { " + pad + " return x } } return g()() } let x = 1; f(); f()"), "3");
    EXPECT_EQ(run("function f() { 'use strict'; " + pad + " return this === undefined } f()"), "true");
    EXPECT_EQ(run("function f() { " + pad + " return arguments.length + (() => arguments[0])() } f(5, 6)"), "7");
    EXPECT_EQ(run("function f() { " + pad + " return new.target === f } [new f() instanceof f, f()].join()"), "true,false");
    EXPECT_EQ(run("var o = { __proto__: { m() { return 4 } }, m() { " + pad + " return super.m() + 1 } }; o.m()"), "5");
    EXPECT_EQ(run("class A { v = 1; get() { " + pad + " return this.v } } class B extends A { constructor() { " + pad + " super(); } "
                  "get() { " + pad + " return super.get() + 1 } } new B().get()"), "2");
    EXPECT_EQ(run("class A { #p = 3; has(o) { " + pad + " return #p in o } get() { " + pad + " return this.#p } } let a = new A(); [a.get(), a.has(a), a.has({})].join()"), "3,true,false");
    EXPECT_EQ(run("function f(z) { class C { w = z; constructor() { " + pad + " this.k = 1 } } return new C().w } f(9)"), "9");
    EXPECT_EQ(run("function* g() { " + pad + " yield 1; yield* [2, 3] } [...g()].join()"), "1,2,3");
    EXPECT_EQ(run("function f(s) { " + pad + " return eval(s) } var q = 8; f('q + s.length')"), "20");
    const std::string f = "function f() { " + pad + " return `a${(function () { " + pad + " return 'b' })()}c` }";
    EXPECT_EQ(run(f + " f() + f.toString().length"), "abc" + std::to_string(f.size()));
    EXPECT_EQ(run("function f() { " + pad + " return /[}]/.test('}') / 1 } f() / 1"), "1");
    EXPECT_EQ(run("function f() { " + pad + " let = 1 ; }").substr(0, 7), "undefin");
    EXPECT_EQ(run("function f() { " + pad + " let a; let a }").substr(0, 19), "throws: SyntaxError");
    EXPECT_EQ(run("function f(n) { " + pad + " return n ? f(n - 1) + 1 : 0 } f(2000)"), "2000");
}

// A body inside one that's read again is passed over to its end, not read once more until
// it's called itself: with all that reading it found (strict, arguments, what it closes over).
TEST(Js, BodiesInsideArePassedOver) {
    const std::string pad = "'" + std::string(120, '.') + "';";
    EXPECT_EQ(run("let log = [];"
                  "function one(a) { " + pad + " let seen = a;"
                  "  function two(b) { " + pad + " var hoisted = b + seen;"
                  "    const three = (c) => { " + pad + " seen += c; return [arguments.length, arguments[0], hoisted, c / 2 / 1].join(); };"
                  "    function strict() { 'use strict'; " + pad + " return this === undefined; }"
                  "    function sloppy() { " + pad + " return this === undefined; }"
                  "    function Made() { " + pad + " const f = () => { " + pad + " return new.target === Made; }; this.ok = f(); }"
                  "    const re = { m() { " + pad + " return () => { " + pad + " return super.toString === Object.prototype.toString; }; } };"
                  "    return [three(8), strict(), sloppy(), new Made().ok, re.m()(), seen, /}{/.test('}{'), `${(() => { " + pad + " return '}'; })()}`].join(' ');"
                  "  }"
                  "  function gen() { " + pad + " function* g() { " + pad + " const inner = function () { " + pad + " return seen; }; yield inner(); yield 2; } return [...g()].join(); }"
                  "  return [two(1, 2), gen(), two(3)].join('|'); }"
                  "log.push(one(10)); log.push(one(20)); log.join(' & ')"),
              "2,1,11,4 true false true true 18 true }|18,2|1,3,21,4 true false true true 26 true }"
              " & 2,1,21,4 true false true true 28 true }|28,2|1,3,31,4 true false true true 36 true }");
    // Lines after one passed over are still counted right.
    EXPECT_EQ(run("function outer() { " + pad + "\n function mid() {\n " + pad + "\n\n return 1; }\n function bad() { " + pad + "\n return new Error('x').stack; }\n"
                  " return [mid(), /:(\\d+):/.exec(bad())[1]].join(); } outer()"),
              "1,7");
}

// Text is looked for in blocks: found at every place in and past them, and only whole.
TEST(Js, TextIsFoundAnywhere) {
    EXPECT_EQ(run("let bad = 0; const base = 'ab'.repeat(40);"
                  " for (let n = 1; n < 24; ++n) for (let at = 0; at + n <= 80; ++at) {"
                  "   const needle = 'x'.repeat(n - 1) + 'y', s = base.slice(0, at) + needle + base.slice(at + n);"
                  "   if (s.indexOf(needle) !== at || !s.includes(needle) || s.indexOf(needle, at) !== at || s.indexOf(needle, at + 1) !== -1) ++bad;"
                  "   if (s.split(needle).length !== 2 || s.replace(needle, '') !== base.slice(0, at) + base.slice(at + n)) ++bad;"
                  " }"
                  " [bad, base.indexOf('abc'), base.indexOf(''), base.indexOf('', 99), base.indexOf('ba', 60), base.split('ab').length,"
                  " ('q'.repeat(50) + 'qz').indexOf('qz'), base.includes('b'.repeat(200))].join()"),
              "0,-1,0,80,61,41,50,false");
    EXPECT_EQ(run("[''.repeat(2147483647).length, 'ab'.repeat(3), 'a'.repeat(0)].join()"), "0,ababab,");
}

// Objects with hundreds of keys keep a shape (big prototypes: their lookups remembered),
// and shapes along one line share their key list: each finds only its own, in order,
// however the objects made along it interleave or branch off it.
TEST(Js, ManyKeysShareOneLine) {
    EXPECT_EQ(run("const a = {}, b = {};"
                  " for (let i = 0; i < 600; ++i) { a['k' + i] = i; if (i < 300) b['k' + i] = -i; }"
                  " const c = {}; for (let i = 0; i < 20; ++i) c['k' + i] = i; c.other = 1; c.k20 = 'x';"
                  " function get(o, k) { return o[k]; } let sum = 0;"
                  " for (let i = 0; i < 600; ++i) sum += a['k' + i];"
                  " const proto = {}; for (let i = 0; i < 400; ++i) proto['m' + i] = function () { return i; };"
                  " const kid = Object.create(proto); let calls = 0; for (let r = 0; r < 3; ++r) for (let i = 0; i < 400; i += 7) calls += kid['m' + i]();"
                  " delete a.k5;"
                  " [sum, b.k299, b.k300, 'k400' in b, Object.keys(b).length, Object.keys(a).length, a.k5, a.k599,"
                  "  Object.keys(c).slice(19).join(), c.k20, c.k21, get(a, 'k10'), get(b, 'k10'), get(c, 'k10'), calls].join(' ')"),
              "179700 -299  false 300 599  599 k19,other,k20 x  10 -10 10 34713");
}

// A function whose own length, name and prototype aren't made yet: lookups of anything
// else through it are remembered, and its own are still there when asked for, wherever
// the lookups that came before were remembered.
TEST(Js, LookupsPastFunctionsNotMadeYet) {
    EXPECT_EQ(run("class P { static s() { return 2; } } class C extends P {}"
                  " function read(o, k) { return o[k]; } function named(f) { return f.name + f.length; }"
                  " let calls = 0, statics = 0, names = '';"
                  " for (let i = 0; i < 50; ++i) {"
                  "   const f = new Function('a', 'b', 'return a + b');"
                  "   calls += f.call(null, i, 1); statics += C.s();"
                  "   const g = function gee(x) {}; read(g, 'apply'); read(g, 'bind');"
                  "   if (i % 10 === 0) names += named(g) + read(g, 'name') + read(g, 'length') + typeof read(g, 'prototype') + ',';"
                  " }"
                  " [calls, statics, names, Object.getOwnPropertyNames(function h(a) {}).sort().join()].join(' ')"),
              "1275 100 gee1gee1object,gee1gee1object,gee1gee1object,gee1gee1object,gee1gee1object, arguments,caller,length,name,prototype");
}

// A place that meets objects of many shapes remembers several finds, and that a key is
// nowhere; each still right when a prototype gets the key, or an accessor, or an object
// of the same shape has another chain.
TEST(Js, PlacesRememberSeveralShapes) {
    EXPECT_EQ(run("function read(o) { return o.x; } function tag(o) { return o.missing; }"
                  " class A { get x() { return 'getter'; } } class B extends A {}"
                  " const kinds = [{ x: 1 }, { y: 0, x: 2 }, { z: 0, y: 0, x: 3 }, Object.create({ x: 4 }), new B(), { w: 0, x: 6 }];"
                  " let seen = ''; for (let r = 0; r < 3000; ++r) for (const k of kinds) { const v = read(k); if (r === 2999) seen += v + ','; }"
                  " let absent = 0; const plain = {}, bare = Object.create(null);"
                  " for (let r = 0; r < 3000; ++r) { if (tag(plain) === undefined) ++absent; if (tag(bare) === undefined) ++absent; }"
                  " Object.prototype.missing = 'now'; const after = [tag(plain), tag(bare)]; delete Object.prototype.missing;"
                  " const P = {}; const kid = Object.create(P); for (let r = 0; r < 3000; ++r) tag(kid);"
                  " P.missing = 'on P'; const onP = tag(kid);"
                  " Object.defineProperty(P, 'missing', { get() { return 'got'; } }); const got = tag(kid);"
                  " function name(o) { return o.toString === Object.prototype.toString; }"
                  " let named = 0; for (let r = 0; r < 3000; ++r) { if (name({})) ++named; if (name(Object.create(null)) === false) ++named; }"
                  " [seen, absent, after.join(), tag(plain), onP, got, named].join(' ')"),
              "1,2,3,4,getter,6, 6000 now,  on P got 6000");
}

// A function called by machine code stops part way, when what it called has meanwhile had its
// own machine code given up: gone on with by the interpreter. (Crashed: youtube.com, scrolled.)
TEST(Js, MachineCodeGivenUpWhileItsCallGoesOn) {
    EXPECT_EQ(run(R"JS(
        (function () {
          const plain = () => 1, bound = ((a) => a).bind(null, 7);   // (a bound one is the interpreter's to call)
          function f(g, h) { g(); return h(); }
          function F(g, h) { g(); this.v = h(); }
          const drive = (g, h, n) => { let v; for (let i = 0; i < n; i++) v = f(g, h); return v; };
          const driveNew = (g, h, n) => { let v; for (let i = 0; i < n; i++) v = new F(g, h).v; return v; };
          drive(plain, plain, 40000);
          driveNew(plain, plain, 40000);
          let turn = 0;
          const a = drive(() => { if (++turn === 5) for (let i = 0; i < 100; i++) f(plain, bound); }, bound, 9);
          turn = 0;
          const b = driveNew(() => { if (++turn === 5) for (let i = 0; i < 100; i++) new F(plain, bound); }, bound, 9);
          return a + ' ' + b;
        })()
        )JS"),
              "7 7");
}

// A function's tree goes once it's compiled, but for what its code still asks of it: names,
// texts, what's called in an error, and the functions and classes inside (their parameters'
// defaults, fields and arrows' expressions with them), at whatever time each first runs.
TEST(Js, CompiledBodiesLeaveWhatRuns) {
    EXPECT_EQ(run(R"JS(
        function outer(k) {
          const later = [];
          class C {
            #x = 7; f = () => this.#x + k; static s = `t${1 + 1}u`; ['c' + k] = [k, 'v'];
            m(a = () => this.#x, { b = 2, ...c } = {}) { return a() + b + Object.keys(c).length; }
            get g() { return this.#x * 2; }
          }
          later.push(() => new C().f(), () => C.s, () => new C()['c' + k][1], () => new C().m(undefined, { b: 1, z: 1 }), () => new C().g);
          later.push(function named(n) { return n ? named(n - 1) + 1 : 0; }, (a, b = a => a + k) => b(a ?? 1));
          later.push(() => { try { k.nope(); } catch (e) { return e.message; } }, () => { try { k?.x.y(); } catch (e) { return e.message; } });
          later.push(() => { try { new later.nope(); } catch (e) { return e.message; } }, () => /a(\d)/gi.exec('xA5').join() + `<${k}|${k + 1}>`);
          return later;
        }
        const made = [outer(1), outer(2)];   // (compiled at the first; what's in it runs only now)
        made.map(fs => fs.map(f => f(3)).join(' ')).join(' / ');
        )JS"),
              "8 t2u v 9 14 3 4 nope is not a function can't read property 'y' of undefined nope is not a constructor A5,5<1|2> / 9 t2u v 9 14 3 5 nope is not a function can't read property 'y' of undefined nope is not a constructor A5,5<2|3>");
}

// Names of several kinds at once (read off an object, set on it, from outside) each find
// their own place in the tables of what was found before.
// One giant function around everything, as youtube.com's main script has: what getting it
// ready takes grows as it does, not faster (each name was looked for through all of the
// function's memory: a fifth of that script's time). Compared with itself, eight times
// shorter, so that a slow computer is no matter. What this thread itself worked, not the
// time that passed: other tests run beside it. The best of five each, in turns, so that a
// busy moment meets both (once it met the long one alone: 14.65). As it is: 9 to 12
// times as long on a busy computer, 13 to 13.5 on a quiet one. With the names looked for
// through all of it again: 20 to 25.
TEST(Js, GiantFunctionsArePreparedInStep) {
    const auto script = [](int statements) {
        std::string s = "(function () { var o = { x: 1, y: 2, n: 0 }, f = function (v) { return v & 1023; };\n";
        for (int i = 0; i < statements; ++i) {
            const std::string n = std::to_string(i);
            s += "o.x = f(o.y + " + n + "); o.y = o.x ^ o.n; o.n = o.n + 1;";
            if (i % 50 == 0) s += "o.g" + std::to_string(i % 500) + " = function (a) { return a + o.x + " + n + "; };";
            if (i % 40 == 0) s += "\n";
        }
        return s + " return o.n + ' ' + (typeof o.g50) + ' ' + (o.g0(1) - o.x); })()";
    };
    const auto worked = [] {
        timespec t{};
        ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
        return static_cast<double>(t.tv_sec) * 1e3 + static_cast<double>(t.tv_nsec) / 1e6;
    };
    const auto once = [&](const std::string& s, int statements) {
        const double t0 = worked();
        const std::string got = run(s);
        const double ms = worked() - t0;
        // (g0 as last set: at the last multiple of 500.)
        EXPECT_EQ(got, std::to_string(statements) + " function " + std::to_string(1 + (statements - 1) / 500 * 500));
        return ms;
    };
    const std::string shorter = script(6000), longer = script(48000);
    double small = 1e9, big = 1e9;
    for (int i = 0; i < 5; ++i) {
        small = std::min(small, once(shorter, 6000));
        big = std::min(big, once(longer, 48000));
    }
    RecordProperty("times_as_long", std::to_string(big / small));
    EXPECT_LT(big, small * 17) << small << " ms, then " << big << " ms for eight times as much";
}

TEST(Js, NamesOfSeveralKinds) {
    EXPECT_EQ(run(R"JS(
        var g1 = 1, g2 = 2, a, b, c = 0;
        function mix(o, i) {
          ({ a, b } = o);                  // (a, b: read off o, and names from outside)
          ({ a: o.z, ...c } = o);
          o.x += i; o.y = o.x + g1; o.n ??= 5; g2 += o.y; delete o.n;
          const k = { x: a, y: b, w: o.z };
          try { nope(); } catch (e) { k.e = e.message; }
          return typeof missing + k.x + k.y + k.w + k.e + o.y;
        }
        function P(i) { this.a = i; this.b = i * 2; if (i % 3) this.c = i; else this.d = i; }
        let s = 0, last;
        for (let i = 0; i < 3000; ++i) {   // (long enough for the machine code)
          const p = new P(i);
          p.x = 1; p.y = 2;
          last = mix(p, i);
          s = (s + last.length + g2 + a + b) % 1000003;
        }
        [s, last, g2, a, b, JSON.stringify(c)].join(' ');
        )JS"),
              "618555 undefined299959982999nope is not defined3001 4504502 2999 5998 {\"b\":5998,\"c\":2999,\"x\":1,\"y\":2,\"z\":2999}");
}

// Functions declared in a block of strict code are made as it's entered, each turn of a
// loop its own, and seen by one another; not outside it.
TEST(Js, FunctionsInBlocksOfStrictCode) {
    const std::string src = R"JS('use strict';
        function t(k) {
          const out = [];
          { out.push(typeof a, a()); function a() { return b() + k; } function b() { return 'b'; } }
          out.push(typeof a);
          const fs = [];
          for (let i = 0; i < 3; i++) { fs.push(f); function f() { return i * 2; } }
          out.push(fs.map(x => x()).join());
          switch (k) { case 0: out.push(g()); break; default: out.push(g() + 1); function g() { return 'g'; } }
          { let h = 1; { function h() { return 'in'; } out.push(h()); h = 5; out.push(h); } out.push(h); }
          try { { function q() { throw new Error('q'); } q(); } } catch (e) { out.push(e.message); }
          return out.join('|');
        }
        let r; for (let i = 0; i < 300; i++) r = t(i % 2);
        t(0) + ' ' + r;)JS";
    EXPECT_EQ(run(src), "function|b0|undefined|0,2,4|g|in|5|1|q function|b1|undefined|0,2,4|g1|in|5|1|q");
}

// Small helpers a page calls for every object it makes (Babel's defineProperty and
// toPropertyKey): a field set by a key held in a variable, text joined with +, a throw
// that never runs. Each kept its function out of the machine code's calls; now there,
// they do what the interpreter does (setters, read-only and frozen objects, a proxy,
// an array's length, what + throws).
TEST(Js, HelpersThatSetByKeyJoinTextAndMayThrow) {
    const std::string src = R"JS(
        var out = [], hits = 0, sym = Symbol('q');
        var proto = { set s(v) { hits += v; } }; Object.defineProperty(proto, 'ro', { value: 1, writable: false });
        function Cls() {} Cls.prototype = proto;
        function setk(o, k, v) { o[k] = v; return o; }
        var frozen = Object.freeze({ a: 1 }), keys = ['a', 'words', 's', 'ro', '12', 'length', sym];
        for (var i = 0; i < 3000; i++) {
          var o = i % 5 == 0 ? new Cls() : {}, k = keys[i % 7];
          setk(o, k, i); setk(frozen, 'a', i); setk(frozen, 'z', i);
          if (i > 2990) out.push(Object.keys(o).join() + ':' + String(o[k]) + ':' + Object.getOwnPropertySymbols(o).length);
        }
        var a = []; setk(a, 'x', 1); setk(a, 'length', 2); setk(a, '1', 7);
        var p = new Proxy({}, { set(t, kk, v) { t[kk] = v * 2; return true; } }); setk(p, 'a', 4);
        out.push(hits, frozen.a, frozen.z, a.length, a.x, a[1], p.a);
        function strictSet(o, k, v) { 'use strict'; o[k] = v; }
        var e1 = 0; for (var i = 0; i < 3000; i++) { try { strictSet(i % 100 == 99 ? frozen : {}, 'a', i); } catch (e) { e1++; } }
        function add(x, y) { return x + y; }
        var vals = [1, 's', '', null, undefined, true, -0, 10n, { toString() { return 'O'; } }, [1, 2], sym], sums = [];
        for (var r = 0; r < 300; r++) for (var i = 0; i < vals.length; i++) for (var j = 0; j < vals.length; j++) {
          var x; try { x = String(add(vals[i], vals[j])); } catch (e) { x = 'E'; } if (r == 299) sums.push(x); }
        function app(n, s) { var t = ''; for (var i = 0; i < n; i++) { t += s; t += i; if (i % 3 == 0) t += null; } return t; }
        for (var i = 0; i < 300; i++) var z = app(4, i % 2 ? 'ab' : 7);
        function cat(v) { var t = v, u = t; t += 'x'; t += t; return u + '|' + t; }
        for (var i = 0; i < 3000; i++) var c = cat(i % 2 ? 'q' : 3);
        function thr(e, t) { if (typeof e != 'object' || !e) return e; if (t > 5) throw TypeError('bad ' + t); return t; }
        var n = 0, m = 0, first = ''; for (var i = 0; i < 6000; i++) { try { n += thr(i % 3 ? i : {}, i % 10); } catch (e) { if (!m++) first = e.message; } }
        out.push(e1, z, c, n, m, first);
        out.join(' ') + ' ' + sums.join();)JS";
    EXPECT_EQ(run(src), "s:2991:0 ro:2992:0 12:2993:0 length:2994:0 :2995:1 a:2996:0 words:2997:0 s:2998:0 ro:2999:0 127500 1  2 1 7 8 30 ab0nullab1ab2ab3null q|qxqx 12003000 800 bad 6 2,1s,1,1,NaN,2,1,E,1O,11,2,E,s1,ss,s,snull,sundefined,strue,s0,s10,sO,s1,2,E,1,s,,null,undefined,true,0,10,O,1,2,E,1,nulls,null,0,NaN,1,0,E,nullO,null1,2,E,NaN,undefineds,undefined,NaN,NaN,NaN,NaN,E,undefinedO,undefined1,2,E,2,trues,true,1,NaN,2,1,E,trueO,true1,2,E,1,0s,0,0,NaN,1,0,E,0O,01,2,E,E,10s,10,E,E,E,E,20,10O,101,2,E,O1,Os,O,Onull,Oundefined,Otrue,O0,O10,OO,O1,2,E,1,21,1,2s,1,2,1,2null,1,2undefined,1,2true,1,20,1,210,1,2O,1,21,2,E,E,E,E,E,E,E,E,E,E,E,E");
}

// What a list's own functions do with one that isn't plain, and one element far past the end
// (it took 16 GB of nothing before it, and the page's program with it).
TEST(Js, ArraysThatArentPlain) {
    const std::string src = R"JS(var out = [], t = function (f) { try { return f(); } catch (e) { return e.name; } };
        var far = [1, 2]; Object.defineProperty(far, '999999999', { get: function () { return 7; }, configurable: true });
        out.push(far.length, far[999999999], far[1]);
        out.push(JSON.stringify(Array.prototype.reverse.call({ length: 4, 0: 'a', 1: 'b', 3: 'd' })));
        out.push(JSON.stringify(Array.prototype.reverse.call({ length: 3, 0: 'a', 1: 'b', 2: 'c' })), [1, 2, 3].reverse().join());
        out.push(t(function () { return Object.freeze([1, 2]).reverse(); }), t(function () { return Object.freeze([1, 2]).fill(0); }), t(function () { return Object.freeze([]).reverse().length; }));
        out.push(new Array(5).fill(3).join(), [1, , 3].fill(0, 1).join(), [1, 2, 3].fill(9, -1).join(), JSON.stringify(Array.prototype.fill.call({ length: 2 }, 1)));
        var ro = [1, 2, 3]; Object.defineProperty(ro, 1, { value: 5, writable: false }); out.push(t(function () { return ro.fill(0); }), ro.join());
        var set = [1, 2, 3], seen = []; Object.defineProperty(set, 1, { set: function (v) { seen.push(v); }, get: function () { return 'g'; } }); out.push(set.fill(4).join(), seen.join());
        var sealed = Object.preventExtensions([1, 2, 3]); out.push(sealed.reverse().join(), sealed.fill(6).join());
        out.join(' ');)JS";
    EXPECT_EQ(run(src), "2 7 2 {\"0\":\"d\",\"2\":\"b\",\"3\":\"a\",\"length\":4} {\"0\":\"c\",\"1\":\"b\",\"2\":\"a\",\"length\":3} 3,2,1 "
                        "TypeError TypeError 0 3,3,3,3,3 1,0,0 1,2,9 {\"0\":1,\"1\":1,\"length\":2} TypeError 0,5,3 4,g,4 4 3,2,1 6,6,6");
}

// An optional chain cut short, in each place it can be, by the VM and by walking the tree
// (which code with a `with` is run by): what's after it is as ever.
TEST(Js, OptionalChainsCutShort) {
    const std::string body = R"JS(var out = [], calls = 0, n = null, u, f = function () { calls++; return null; }, o = { b: { c: 1, m: function (x) { return this.c + (x || 0); } }, f: f };
        out.push(n?.a, n?.a.b.c, n?.a(f()), n?.[f()], n?.a.b(f()).c[f()], u?.(f()), calls);
        out.push(o?.b.c, o.x?.y(f()).z, o.b.m?.(o.b.x?.q.w), o?.b.m(n?.z), (o?.b).m(1), o.f()?.x.y, calls);
        out.push([n?.a.b, 5, o?.b.c].join(), (n?.a.b ?? 'd') + o.b.m(2), typeof n?.a.b(), delete n?.a.b, delete o?.b.zz, `${n?.q.r}`);
        var e = ''; try { (n?.a).b; } catch (x) { e = x.name; } try { o.b?.c.d.e; } catch (x) { e += x.name; } try { o?.b.nope(n?.a.b); } catch (x) { e += x.name; } out.push(e);
        for (var i = 0; i < 3; i++) out.push(n?.a.b.c === undefined ? i : 'x', o.b.m(i));
        out.push((function (a, b) { return arguments.length + ':' + a + b; })(n?.a.b, 1));
        return out.map(String).join(' ');)JS";
    const std::string want = "undefined undefined undefined undefined undefined undefined 0 1 undefined 1 1 2 undefined 1 ,5,1 d3 undefined true true undefined "
                             "TypeErrorTypeErrorTypeError 0 1 1 2 2 3 2:undefined1";
    EXPECT_EQ(run("(function () {" + body + "})()"), want);
    EXPECT_EQ(run("(function () { with ({}) {" + body + "} })()"), want);
}

// Tagged templates, by the VM and by walking the tree (code with a `with`): the same texts each
// time, what's between them in order, `this` for a method, and a function that has only them.
TEST(Js, TaggedTemplates) {
    const std::string body = R"JS(var out = [], log = [], seen = [];
        var tag = function (s) { seen.push(s); return s.join('_') + '|' + s.raw.join('_') + '|' + [].slice.call(arguments, 1).join() + '|' + arguments.length; };
        var o = { k: 'K', t: function (s, a) { return this.k + s[0] + a; }, get g() { log.push('g'); return tag; }, make: function (x) { return function (s, a) { return x + s[0] + a; }; } };
        var v = function (x) { log.push(x); return x; };
        out.push(tag`a\n${v(1)}b${v(2)}`, tag``, tag`\u{zz}${3}`, o.t`x${v(4)}`, o['t']`y${5}`, o.g`q${v(6)}`, o.make('m')`n${7}`, log.join());
        seen = []; for (var i = 0; i < 300; i++) var last = tag`s${i}t`; out.push(last, seen[0] === seen[299], seen[0] === (tag`s${i}t`, seen[300]));
        var nested = tag`1${tag`2${3}`}4`; out.push(nested, tag`f${function () { return i; }()}`);
        try { o.none`z`; } catch (e) { out.push(e.name); } try { undefinedTag`z`; } catch (e) { out.push(e.name); }
        out.push(String.raw`\n${1}\t`, (function () { return tag`${arguments.length}`; })(1, 2));
        return JSON.stringify(out);)JS";
    const std::string want = R"JS(["a\n_b_|a\\n_b_|1,2|3","|||1","_|\\u{zz}_|3|2","Kx4","Ky5","q_|q_|6|2","mn7","1,2,4,g,6","s_t|s_t|299|2",true,false,"1_4|1_4|2_|2_|3|2|2","f_|f_|300|2","TypeError","ReferenceError","\\n1\\t","_|_|2|2"])JS";
    EXPECT_EQ(run("(function () {" + body + "})()"), want);
    EXPECT_EQ(run("(function () { with ({}) {" + body + "} })()"), want);
}

// new with a ...list, by the VM and by walking the tree.
TEST(Js, NewWithSpread) {
    const std::string body = R"JS(var out = [], log = [], v = function (x) { log.push(x); return x; };
        function P(a, b, c) { this.s = [a, b, c, arguments.length].join('/'); this.t = new.target === P; }
        class Q extends P { constructor(...a) { super(...a, 9); } }
        var l = [1, 2], p = new P(...l), q = new P(v(0), ...l, v(3)), z = new P(...[]), k = new Q(...new Set([7, 8]));
        out.push(p.s, p.t, q.s, z.s, k.s, k.t, log.join(), new Date(...[2020, 1, 3]).getDate(), new Array(...[1, , 3]).length, new (class { constructor(x) { this.x = x; } })(..."ab").x);
        try { new l(...l); } catch (e) { out.push(e.name); } try { new P(...5); } catch (e) { out.push(e.name); }
        for (var i = 0, n = 0; i < 300; i++) n += new P(...l).s.length; out.push(n, l.join());
        return out.map(String).join(' ');)JS";
    const std::string want = "1/2//2 true 0/1/2/4 ///0 7/8/9/3 false 0,3 3 3 a TypeError TypeError 1800 1,2";
    EXPECT_EQ(run("(function () {" + body + "})()"), want);
    EXPECT_EQ(run("(function () { with ({}) {" + body + "} })()"), want);
}
