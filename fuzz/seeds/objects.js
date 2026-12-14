const o = { a: 1, get b() { return this.a + 1; }, [Symbol.toPrimitive](h) { return h === "number" ? 42 : "s"; } };
for (let i = 0; i < 100; i++) { o["k" + (i % 7)] = i; delete o["k" + (i % 3)]; }
Object.defineProperty(o, "c", { get() { return o.b; }, configurable: true });
JSON.parse(JSON.stringify({ x: [1, { y: "z" }], n: null })); +o; `${o}`;
const p = new Proxy({}, { get: (t, k) => k, has: () => true }); "q" in p; p.zz;
