function* g(n) { for (let i = 0; i < n; i++) { try { yield i; } finally { n--; } } return n; }
for (const v of g(20)) if (v > 5) break;
const it = g(3); it.next(); it.throw(new Error("x")) ;
