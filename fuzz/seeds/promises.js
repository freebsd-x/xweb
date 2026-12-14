async function a(x) { await null; if (x > 3) throw x; return a(x + 1); }
a(0).then(v => v, e => e).finally(() => {});
Promise.all([1, Promise.resolve(2), a(5)]).catch(() => {});
Promise.race([]).then(() => {});
