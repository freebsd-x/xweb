function f(a, b) { let s = 0; for (let i = 0; i < a; i++) s = (s + i * b) | 0; return s; }
for (let k = 0; k < 200; k++) f(k, k - 100);
f(1e9 > 0 ? 3 : 0, 2.5); f("7", {}); f(undefined, null);
