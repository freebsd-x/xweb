class A { #x = 1; static s = 2; get x() { return this.#x; } set x(v) { this.#x = v; } m() { return super.toString(); } }
class B extends A { constructor() { super(); this.y = [...arguments]; } m() { return super.m() + this.x; } }
for (let i = 0; i < 100; i++) { const o = new B(i, i); o.x = i; o.m(); }
Object.setPrototypeOf(B.prototype, null);
