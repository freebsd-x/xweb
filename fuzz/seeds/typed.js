const b = new ArrayBuffer(64); const u = new Uint8Array(b, 8); const d = new DataView(b);
for (let i = 0; i < 300; i++) { u[i & 63] = i; d.setFloat64(i & 7, i / 3, true); }
const f = new Float64Array([1.5, -0, NaN, Infinity]); f.sort(); new Int32Array(f).reverse();
u.subarray(2, -1).fill(255); Array.from(u.slice(0, 4));
