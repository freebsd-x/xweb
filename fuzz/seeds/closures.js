function counter() { let n = 0; return { inc: () => ++n, get: function () { return n; } }; }
const c = counter(); for (let i = 0; i < 100; i++) c.inc();
const fs = []; for (var i = 0; i < 10; i++) fs.push(() => i); fs.map(g => g());
(function r(d) { return d <= 0 ? 0 : 1 + r(d - 1); })(50);
