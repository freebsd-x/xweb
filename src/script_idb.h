#pragma once

// IndexedDB, as pages have it: databases, stores, indexes, transactions, cursors, all here in
// JavaScript over a small ordered store of bytes the browser keeps (Host::idb), one for each
// address. That one knows spaces of records in the order of their keys' bytes, and does this:
//   'R' space lo hi flags limit     the records from lo to before hi ("" for no end)
//   'M' space n key...              those keys' values
//   'N' space lo hi                 how many there are
//   'W' n change...                 all of the changes, or none ('S' space key value,
//                                   'D' space key, 'X' space: emptied, 'P' prefix: such spaces)
//   'L' token database mode n store... space key    a turn with it (shared/idb_locks.h): whether
//                                   it's had, and then that record
//   'U' token                       done with it
// What a transaction writes is held here till it commits, and read over what's kept: so one
// that's given up has changed nothing. Transactions wait for each other as the standard has
// it: a page's own here, in their order, and those of its workers and of other tabs by the
// turns above. A connection whose database was changed elsewhere meanwhile finds out at its
// next transaction: that's given up, "versionchange" said, and it's closed.
namespace fbx::xweb {
inline constexpr const char* kIdbPrelude = R"JS(
(function (global) {
  'use strict';
  const ask = global.__xwebIdb;
  delete global.__xwebIdb;
  if (typeof ask !== 'function') return;
  const err = (name, message) => new DOMException(message, name);
  const bad = (name, message) => { throw err(name, message); };
  const chars = String.fromCharCode;
  const bytesOf = (s) => { const u = new Uint8Array(s.length); for (let i = 0; i < s.length; i++) u[i] = s.charCodeAt(i); return u; };
  const stringOf = (u) => { let s = ''; for (let i = 0; i < u.length; i += 8192) s += chars.apply(null, u.subarray(i, i + 8192)); return s; };
  const utf8 = new TextEncoder(), text = new TextDecoder();

  // ── Keys, as bytes that sort as the keys do ──
  const INVALID = {};
  const f64 = new DataView(new ArrayBuffer(8));
  const number = (n) => {
    f64.setFloat64(0, n === 0 ? 0 : n);
    let s = '';
    const minus = f64.getUint8(0) & 128;
    for (let i = 0; i < 8; i++) { const b = f64.getUint8(i); s += chars(minus ? b ^ 255 : i ? b : b | 128); }
    return s;
  };
  // (null: not a key.) A number, a date, a string, bytes, a list of keys, in that order.
  const encodeKey = (v, seen) => {
    if (typeof v === 'number') return v !== v ? null : '\x10' + number(v);
    if (typeof v === 'string') {
      let s = '\x30';
      for (let i = 0; i < v.length; i++) {
        const c = v.charCodeAt(i);
        s += c < 0x7F ? chars(c + 1) : c < 0x3F7F ? chars(0x80 | ((c - 0x7F) >> 8), (c - 0x7F) & 255) : chars(0xC0, c >> 8, c & 255);
      }
      return s + '\0';
    }
    if (v instanceof Date) { const t = v.getTime(); return t !== t ? null : '\x20' + number(t); }
    if (v instanceof ArrayBuffer || ArrayBuffer.isView(v)) {
      const u = v instanceof ArrayBuffer ? new Uint8Array(v) : new Uint8Array(v.buffer, v.byteOffset, v.byteLength);
      let s = '\x40';
      for (const b of u) s += b ? chars(b) : '\0\xFE';   // (a zero, and the end, told apart)
      return s + '\0\0';
    }
    if (Array.isArray(v)) {
      seen = seen || new Set();
      if (seen.has(v)) return null;
      seen.add(v);
      let s = '\x50';
      for (let i = 0; i < v.length; i++) {
        if (!Object.hasOwn(v, i)) return null;
        const k = encodeKey(v[i], seen);
        if (k === null) return null;
        s += k;
      }
      seen.delete(v);
      return s + '\0';
    }
    return null;
  };
  // The key at `at.i`, which goes past it.
  const decodeKey = (s, at) => {
    const tag = s.charCodeAt(at.i++);
    if (tag === 0x10 || tag === 0x20) {
      const minus = !(s.charCodeAt(at.i) & 128);
      for (let i = 0; i < 8; i++) { const b = s.charCodeAt(at.i++); f64.setUint8(i, minus ? b ^ 255 : i ? b : b & 127); }
      const n = f64.getFloat64(0);
      return tag === 0x10 ? n : new Date(n);
    }
    if (tag === 0x30) {
      let out = '';
      for (let c; (c = s.charCodeAt(at.i++));) out += chars(c < 0x80 ? c - 1 : c === 0xC0 ? (s.charCodeAt(at.i++) << 8) | s.charCodeAt(at.i++) : (((c & 0x3F) << 8) | s.charCodeAt(at.i++)) + 0x7F);
      return out;
    }
    if (tag === 0x40) {
      const out = [];
      for (;;) { const b = s.charCodeAt(at.i++); if (b) out.push(b); else if (s.charCodeAt(at.i++) === 0) break; else out.push(0); }
      return new Uint8Array(out).buffer;
    }
    const out = [];
    while (s.charCodeAt(at.i) !== 0) out.push(decodeKey(s, at));
    at.i++;
    return out;
  };
  const keyFrom = (s) => decodeKey(s, { i: 0 });
  const toKey = (v) => { const k = encodeKey(v); if (k === null) bad('DataError', 'The parameter is not a valid key.'); return k; };

  // ── Values, as bytes ──
  const views = ['Int8Array', 'Uint8Array', 'Uint8ClampedArray', 'Int16Array', 'Uint16Array', 'Int32Array', 'Uint32Array', 'Float32Array', 'Float64Array', 'BigInt64Array', 'BigUint64Array', 'DataView'];
  class Writer {
    constructor() { this.u = new Uint8Array(256); this.n = 0; }
    room(k) { if (this.n + k > this.u.length) { const u = new Uint8Array(Math.max(this.u.length * 2, this.n + k)); u.set(this.u.subarray(0, this.n)); this.u = u; } }
    byte(b) { this.room(1); this.u[this.n++] = b; }
    int(v) { this.room(4); for (let i = 0; i < 4; i++) this.u[this.n++] = (v >>> (8 * i)) & 255; }
    raw(u) { this.room(u.length); this.u.set(u, this.n); this.n += u.length; }
    bytes(u) { this.int(u.length); this.raw(u); }
    binary(s) { this.int(s.length); this.room(s.length); for (let i = 0; i < s.length; i++) this.u[this.n++] = s.charCodeAt(i); }
    str(s) {   // (as it is, half a pair too: UTF-16 where it isn't all Latin)
      let wide = false;
      for (let i = 0; i < s.length && !wide; i++) wide = s.charCodeAt(i) > 255;
      this.byte(wide ? 1 : 0);
      if (!wide) { this.binary(s); return; }
      this.int(s.length); this.room(2 * s.length);
      for (let i = 0; i < s.length; i++) { const c = s.charCodeAt(i); this.u[this.n++] = c & 255; this.u[this.n++] = c >> 8; }
    }
    done() { return this.u.slice(0, this.n); }
  }
  class Reader {
    constructor(u) { this.u = u; this.i = 0; }
    byte() { return this.u[this.i++]; }
    int() { let v = 0; for (let i = 0; i < 4; i++) v += this.u[this.i++] * 2 ** (8 * i); return v; }
    bytes() { const n = this.int(); return this.u.slice(this.i, this.i += n); }
    binary() { const n = this.int(); return stringOf(this.u.subarray(this.i, this.i += n)); }
    str() {
      if (!this.byte()) return this.binary();
      const n = this.int(), parts = [];
      for (let k = 0; k < n;) { const c = []; for (; k < n && c.length < 4096; k++) { c.push(this.u[this.i] | (this.u[this.i + 1] << 8)); this.i += 2; } parts.push(chars.apply(null, c)); }
      return parts.join('');
    }
  }
  // (`v` is a structured clone already: what can't be cloned has been refused.) Blobs' bytes
  // aren't here at once: `blobs` gets each, with where it goes.
  const encodeValue = (v) => {
    const w = new Writer(), seen = new Map(), blobs = [];
    const put = (x) => {
      switch (typeof x) {
        case 'undefined': return w.byte(0);
        case 'boolean': return w.byte(x ? 2 : 3);
        case 'number': f64.setFloat64(0, x); w.byte(4); return w.raw(new Uint8Array(f64.buffer.slice(0)));
        case 'string': w.byte(5); return w.str(x);
        case 'bigint': w.byte(6); return w.str(String(x));
      }
      if (x === null) return w.byte(1);
      if (seen.has(x)) { w.byte(7); return w.int(seen.get(x)); }
      seen.set(x, seen.size);
      if (Array.isArray(x)) { w.byte(8); w.int(x.length); const own = Object.keys(x); w.int(own.length); for (const k of own) { w.str(k); put(x[k]); } return; }
      if (x instanceof Date) { w.byte(9); f64.setFloat64(0, x.getTime()); return w.raw(new Uint8Array(f64.buffer.slice(0))); }
      if (x instanceof RegExp) { w.byte(10); w.str(x.source); return w.str(x.flags); }
      if (x instanceof Map) { w.byte(11); w.int(x.size); for (const [k, y] of x) { put(k); put(y); } return; }
      if (x instanceof Set) { w.byte(12); w.int(x.size); for (const y of x) put(y); return; }
      if (x instanceof ArrayBuffer) { w.byte(13); return w.bytes(new Uint8Array(x)); }
      if (ArrayBuffer.isView(x)) { w.byte(14); w.byte(views.indexOf(Object.prototype.toString.call(x).slice(8, -1))); w.int(x.byteOffset); w.int(x instanceof DataView ? x.byteLength : x.length); return put(x.buffer); }
      if (x instanceof Error) { w.byte(15); w.str(x.name); w.str(x.message); return; }
      if (x instanceof Blob) {
        w.byte(16); w.str(x.type);
        const file = typeof File === 'function' && x instanceof File;
        w.str(file ? x.name : ''); w.byte(file ? 1 : 0); f64.setFloat64(0, file ? x.lastModified : 0); w.raw(new Uint8Array(f64.buffer.slice(0)));
        blobs.push([w.n, x]);
        return;
      }
      if (x instanceof Boolean || x instanceof Number || x instanceof String) { w.byte(17); return put(x.valueOf()); }
      if (typeof ImageData === 'function' && x instanceof ImageData) { w.byte(18); w.int(x.width); w.int(x.height); return w.bytes(new Uint8Array(x.data.buffer, x.data.byteOffset, x.data.byteLength)); }
      const own = Object.keys(x);
      w.byte(19); w.int(own.length);
      for (const k of own) { w.str(k); put(x[k]); }
    };
    put(v);
    const whole = w.done();
    if (!blobs.length) return whole;
    return Promise.all(blobs.map(([, b]) => b.arrayBuffer())).then((all) => {
      const out = new Writer();
      let from = 0;
      all.forEach((buffer, i) => { out.raw(whole.subarray(from, blobs[i][0])); out.bytes(new Uint8Array(buffer)); from = blobs[i][0]; });
      out.raw(whole.subarray(from));
      return out.done();
    });
  };
  const decodeValue = (u) => {
    const r = new Reader(u), seen = [];
    const real = () => { for (let i = 0; i < 8; i++) f64.setUint8(i, r.byte()); return f64.getFloat64(0); };
    const keep = (x) => { seen.push(x); return x; };
    const get = () => {
      const tag = r.byte();
      switch (tag) {
        case 0: return undefined; case 1: return null; case 2: return true; case 3: return false;
        case 4: return real(); case 5: return r.str(); case 6: return BigInt(r.str()); case 7: return seen[r.int()];
        case 8: { const a = keep(new Array(r.int())); for (let n = r.int(); n--;) { const k = r.str(); a[k] = get(); } return a; }
        case 9: return keep(new Date(real()));
        case 10: { const s = r.str(); return keep(new RegExp(s, r.str())); }
        case 11: { const m = keep(new Map()); for (let n = r.int(); n--;) { const k = get(); m.set(k, get()); } return m; }
        case 12: { const m = keep(new Set()); for (let n = r.int(); n--;) m.add(get()); return m; }
        case 13: return keep(r.bytes().buffer);
        case 14: { const at = seen.push(null) - 1, C = global[views[r.byte()]], offset = r.int(), n = r.int(); return seen[at] = new C(get(), offset, n); }
        case 15: { const name = r.str(), e = keep(new (/^(Eval|Range|Reference|Syntax|Type|URI)Error$/.test(name) ? global[name] : Error)(r.str())); return e; }
        case 16: { const type = r.str(), name = r.str(), file = r.byte(), when = real(), data = r.bytes(); return keep(file ? new File([data], name, { type, lastModified: when }) : new Blob([data], { type })); }
        case 17: { const at = seen.push(null) - 1; return seen[at] = Object(get()); }
        case 18: { const w = r.int(), h = r.int(); return keep(new ImageData(new Uint8ClampedArray(r.bytes().buffer), w, h)); }
        case 19: { const o = keep({}); for (let n = r.int(); n--;) { const k = r.str(), v = get(); if (k === '__proto__') Object.defineProperty(o, k, { value: v, writable: true, enumerable: true, configurable: true }); else o[k] = v; } return o; }
      }
      throw err('DataError', 'What was kept can\'t be read.');
    };
    return get();
  };

  // ── The ordered store ──
  const send = (w) => ask(w.done().buffer).then((b) => { if (!b) throw err('UnknownError', 'The browser couldn\'t keep or read this.'); return new Reader(new Uint8Array(b)); });
  const kept = {
    async range(space, lo, hi, reverse, limit, keys_only) {
      const w = new Writer();
      w.byte(82); w.binary(space); w.binary(lo); w.binary(hi); w.byte((reverse ? 1 : 0) | (keys_only ? 2 : 0)); w.int(limit);
      const r = await send(w), more = r.byte(), n = r.int(), list = [];
      for (let i = 0; i < n; i++) { const k = r.binary(); list.push([k, r.bytes()]); }
      return { list, more: !!more };
    },
    async many(space, keys) {
      const w = new Writer();
      w.byte(77); w.binary(space); w.int(keys.length); for (const k of keys) w.binary(k);
      const r = await send(w);
      return keys.map(() => (r.byte() ? r.bytes() : null));
    },
    async count(space, lo, hi) { const w = new Writer(); w.byte(78); w.binary(space); w.binary(lo); w.binary(hi); return (await send(w)).int(); },
    async write(changes) {
      const w = new Writer();
      w.byte(87); w.int(changes.length);
      for (const [op, space, key, value] of changes) { w.byte(op.charCodeAt(0)); w.binary(space); if (key !== undefined) w.binary(key); if (value !== undefined) w.bytes(value); }
      await send(w);
    },
  };

  // A turn with a database: mode 0 to read, 1 to write (some of its stores), 2 all of it.
  // Asked for till it's had, or `stop` says it's not wanted any more.
  const turn = async (name, mode, scope, stop) => {
    const token = global.crypto.randomUUID();
    const w = new Writer();
    w.byte(76); w.binary(token); w.binary(toKey(name)); w.byte(mode); w.int(scope.length); for (const s of scope) w.binary(toKey(s));
    w.binary('m'); w.binary(toKey(name));
    const done = () => { global.clearInterval(again); const u = new Writer(); u.byte(85); u.binary(token); send(u).catch(() => {}); };
    let again = 0;
    for (let wait = 2; ; wait = Math.min(wait * 2, 60)) {
      const r = await send(w);
      if (r.byte()) {
        const had = r.byte() ? JSON.parse(text.decode(r.bytes())) : null;
        again = global.setInterval(() => { send(w).catch(() => {}); }, 5000);
        return { meta: had, done };
      }
      if (stop()) { done(); return null; }
      await new Promise((ok) => global.setTimeout(ok, wait));
    }
  };

  // What a transaction has written to one space, over what's kept.
  class Over {
    constructor(space) { this.space = space; this.emptied = false; this.now = new Map(); this.sorted = null; }
    set(k, v) { if (!this.now.has(k)) this.sorted = null; this.now.set(k, v); }   // (null: taken out)
    keys() { return this.sorted ??= [...this.now.keys()].sort((a, b) => (a < b ? -1 : a > b ? 1 : 0)); }
    empty() { this.emptied = true; this.now.clear(); this.sorted = null; }
    async get(k) {
      if (this.now.has(k)) return this.now.get(k);
      return this.emptied ? null : (await kept.many(this.space, [k]))[0];
    }
    async many(keys) {
      const out = keys.map((k) => (this.now.has(k) ? this.now.get(k) : null)), left = this.emptied ? [] : keys.map((k, i) => i).filter((i) => !this.now.has(keys[i]));
      if (left.length) (await kept.many(this.space, left.map((i) => keys[i]))).forEach((v, i) => { out[left[i]] = v; });
      return out;
    }
    // At most `limit` records (0: all), [key, value].
    async range(lo, hi, reverse, limit, keys_only) {
      const mine = this.now.size ? this.keys().filter((k) => k >= lo && (hi === '' || k < hi)) : [];
      if (reverse) mine.reverse();
      const before = reverse ? (a, b) => a > b : (a, b) => a < b, out = [];
      let m = 0, more = !this.emptied;
      const take = (k, v) => { if (v !== null) out.push([k, v]); };
      while (more && !(limit && out.length >= limit)) {
        const got = await kept.range(this.space, lo, hi, reverse, limit ? limit - out.length : 0, keys_only);
        for (const [k, v] of got.list) {
          while (m < mine.length && before(mine[m], k)) { take(mine[m], this.now.get(mine[m])); m++; }
          if (m < mine.length && mine[m] === k) { take(k, this.now.get(k)); m++; } else out.push([k, v]);
        }
        more = got.more && got.list.length > 0;
        if (more) { const last = got.list[got.list.length - 1][0]; if (reverse) hi = last; else lo = last + '\0'; }
      }
      if (!more) while (m < mine.length) { take(mine[m], this.now.get(mine[m])); m++; }
      return limit ? out.slice(0, limit) : out;
    }
    async count(lo, hi) {
      if (!this.now.size && !this.emptied) return kept.count(this.space, lo, hi);
      return (await this.range(lo, hi, false, 0, true)).length;
    }
    changes(out) {
      if (this.emptied) out.push(['X', this.space]);
      for (const [k, v] of this.now) if (v === null) { if (!this.emptied) out.push(['D', this.space, k]); } else out.push(['S', this.space, k, v]);
    }
  }
)JS"
R"JS(
  // ── Key paths ──
  const identifier = /^[\p{ID_Start}$_][\p{ID_Continue}$\u200C\u200D]*$/u;
  const validPath = (p) => (Array.isArray(p) ? p.length > 0 && p.every((x) => typeof x === 'string' && validPath(x)) : p === '' || String(p).split('.').every((x) => identifier.test(x)));
  // What's at the path (undefined: nothing).
  const along = (v, path) => {
    if (Array.isArray(path)) { const out = []; for (const p of path) { const x = along(v, p); if (x === undefined) return undefined; out.push(x); } return out; }
    if (path === '') return v;
    for (const name of path.split('.')) {
      if (typeof v === 'string' && name === 'length') v = v.length;
      else if (v instanceof Blob && ['size', 'type', 'name', 'lastModified'].includes(name)) v = v[name];
      else if (v === null || typeof v !== 'object' || !Object.hasOwn(v, name)) return undefined;
      else v = v[name];
      if (v === undefined) return undefined;
    }
    return v;
  };
  const canPutAt = (v, path) => {
    const names = path.split('.'); names.pop();
    for (const name of names) { if (v === null || typeof v !== 'object') return false; if (!Object.hasOwn(v, name)) return true; v = v[name]; }
    return v !== null && typeof v === 'object';
  };
  const putAt = (v, path, key) => { const names = path.split('.'), last = names.pop(); for (const name of names) v = Object.hasOwn(v, name) ? v[name] : (v[name] = {}); v[last] = key; };

  // ── Classes ──
  const inside = Symbol('indexedDB'), $ = (o) => { const s = o?.[inside]; if (!s) throw new TypeError('Illegal invocation'); return s; };
  const own = (o, state) => { Object.defineProperty(o, inside, { value: state }); return o; };
  let making = false;
  const make = (C, state) => { making = true; try { return own(new C(), state); } finally { making = false; } };
  const onlyMine = () => { if (!making) throw new TypeError('Illegal constructor'); };
  const handlers = (C, ...names) => {
    for (const name of names) {
      const slot = Symbol('on' + name);
      Object.defineProperty(C.prototype, 'on' + name, { enumerable: true, configurable: true,
        get() { return this[slot]?.f ?? null; },
        set(f) {
          const was = this[slot];
          if (typeof f !== 'function') { if (was) was.f = null; return; }
          if (was) { was.f = f; return; }
          const now = { f };
          Object.defineProperty(this, slot, { value: now });
          this.addEventListener(name, (e) => { if (now.f && now.f.call(this, e) === false) e.preventDefault(); });
        } });
    }
  };
  // An event at a request goes on to its transaction and database (capturing handlers aside).
  const fire = (target, event, path) => {
    let stopped = false, threw = false;
    const stop = event.stopPropagation, now = event.stopImmediatePropagation;
    event.stopPropagation = function () { stopped = true; stop.call(this); };
    event.stopImmediatePropagation = function () { stopped = true; now.call(this); };
    Object.defineProperty(event, 'target', { value: target, configurable: true });
    for (const t of [target, ...(event.bubbles ? path : [])]) {
      if (stopped) break;
      Object.defineProperty(event, 'currentTarget', { value: t, configurable: true });
      raised = false;
      t.dispatchEvent(event);
      threw ||= raised;
    }
    return { ok: !event.defaultPrevented, threw };
  };
  // (A handler that throws gives its transaction up; the error itself is reported as any.)
  let raised = false;
  if (typeof global.addEventListener === 'function') global.addEventListener('error', () => { raised = true; }, true);

  // One after another, each a task of its own: what a handler asked for is known when the next comes.
  const line = [];
  let running = false;
  const later = (f) => { line.push(f); if (!running) { running = true; global.setTimeout(step, 0); } };
  const step = () => {
    const f = line.shift();
    if (line.length) global.setTimeout(step, 0); else running = false;
    f();
  };

  class IDBVersionChangeEvent extends Event {
    constructor(type, o = {}) { super(type, o); own(this, { from: o.oldVersion ?? 0, to: o.newVersion ?? null }); }
    get oldVersion() { return $(this).from; }
    get newVersion() { return $(this).to; }
  }
  class IDBRequest extends EventTarget {
    constructor() { onlyMine(); super(); }
    get result() { const s = $(this); if (!s.done) bad('InvalidStateError', 'The request has not finished.'); return s.result; }
    get error() { const s = $(this); if (!s.done) bad('InvalidStateError', 'The request has not finished.'); return s.error; }
    get source() { return $(this).source; }
    get transaction() { return $(this).tx; }
    get readyState() { return $(this).done ? 'done' : 'pending'; }
  }
  handlers(IDBRequest, 'success', 'error');
  class IDBOpenDBRequest extends IDBRequest {}
  handlers(IDBOpenDBRequest, 'blocked', 'upgradeneeded');
  const request = (C, source, tx) => make(C, { source, tx, done: false, result: undefined, error: null });
  const settle = (r, result, error) => { const s = $(r); s.done = true; s.result = error ? undefined : result; s.error = error; };

  const names = (list) => {
    const l = [...list].sort((a, b) => (a < b ? -1 : a > b ? 1 : 0));
    Object.defineProperties(l, { item: { value: (i) => l[i] ?? null }, contains: { value: (x) => l.includes(String(x)) } });
    return l;
  };

  class IDBKeyRange {
    constructor() { onlyMine(); }
    get lower() { const s = $(this); return s.lo === null ? undefined : keyFrom(s.lo); }
    get upper() { const s = $(this); return s.hi === null ? undefined : keyFrom(s.hi); }
    get lowerOpen() { return $(this).lo_open; }
    get upperOpen() { return $(this).hi_open; }
    includes(key) { const s = $(this), k = toKey(key); return (s.lo === null || (s.lo_open ? k > s.lo : k >= s.lo)) && (s.hi === null || (s.hi_open ? k < s.hi : k <= s.hi)); }
    static only(v) { const k = toKey(v); return span(k, k, false, false); }
    static lowerBound(v, open = false) { return span(toKey(v), null, !!open, true); }
    static upperBound(v, open = false) { return span(null, toKey(v), true, !!open); }
    static bound(a, b, a_open = false, b_open = false) {
      const lo = toKey(a), hi = toKey(b);
      if (lo > hi || (lo === hi && (a_open || b_open))) bad('DataError', 'The lower key is greater than the upper key.');
      return span(lo, hi, !!a_open, !!b_open);
    }
  }
  const span = (lo, hi, lo_open, hi_open) => make(IDBKeyRange, { lo, hi, lo_open, hi_open });
  // Its bytes: from, to before. (No key goes on where another ends, so \xFF is just past one,
  // and past an index's records of that key.)
  const bounds = (q, needed) => {
    if (q === undefined || q === null) { if (needed) bad('DataError', 'No key or key range specified.'); return ['', '']; }
    const s = q instanceof IDBKeyRange ? $(q) : null, k = s ? null : toKey(q);
    if (!s) return [k, k + '\xFF'];
    return [s.lo === null ? '' : s.lo_open ? s.lo + '\xFF' : s.lo, s.hi === null ? '' : s.hi_open ? s.hi : s.hi + '\xFF'];
  };
  const amount = (n) => { if (n === undefined) return 0; n = Number(n); if (!(n >= 0 && n <= 4294967295)) throw new TypeError('The count is out of range.'); return Math.floor(n); };

  // ── Transactions ──
  class IDBTransaction extends EventTarget {
    constructor() { onlyMine(); super(); }
    get mode() { return $(this).mode; }
    get db() { return $(this).db; }
    get error() { return $(this).error; }
    get durability() { return $(this).durability; }
    get objectStoreNames() { const s = $(this); return names(s.mode === 'versionchange' ? Object.keys($(s.db).meta.stores) : s.scope); }
    objectStore(name) {
      const s = $(this);
      if (s.over) bad('InvalidStateError', 'The transaction has finished.');
      name = String(name);
      const meta = (s.mode === 'versionchange' || s.scope.includes(name)) && Object.hasOwn($(s.db).meta.stores, name) ? $(s.db).meta.stores[name] : null;
      if (!meta) bad('NotFoundError', 'The specified object store was not found.');
      return storeOf(this, name, meta);
    }
    abort() { const s = $(this); if (s.over || s.committing) bad('InvalidStateError', 'The transaction has finished.'); giveUp(this, null); }
    commit() { const s = $(this); if (!s.active || s.committing) bad('InvalidStateError', 'The transaction is not active.'); s.active = false; s.committing = true; go(this); }
  }
  handlers(IDBTransaction, 'complete', 'error', 'abort');
  const storeOf = (tx, name, meta) => { const s = $(tx); let o = s.stores.get(meta); if (!o) s.stores.set(meta, o = make(IDBObjectStore, { tx, name, meta, indexes: new Map(), gone: false })); return o; };
  const spaceOf = (db, store, index) => $(db).meta.id + '/' + store.id + (index ? '/' + index.id : '');
  const over = (tx, space) => { const w = $(tx).writes; let o = w.get(space); if (!o) w.set(space, o = new Over(space)); return o; };

  // Which may run now: those whose stores none before them in the line is writing, or all if they only read.
  const waiting = new Map();   // a database's name -> its transactions, in order
  const lineOf = (name) => { let l = waiting.get(name); if (!l) waiting.set(name, l = []); return l; };
  const canStart = (tx) => {
    const s = $(tx);
    for (const other of s.line) {
      if (other === tx) return true;
      const o = $(other);
      if ((s.mode !== 'readonly' || o.mode !== 'readonly') && o.scope.some((n) => s.scope.includes(n))) return false;
    }
    return true;
  };
  const begin = (db, scope, mode, durability = 'default') => {
    const tx = make(IDBTransaction, { db, scope, mode, durability, error: null, active: true, started: false, over: false, committing: false, busy: false,
                                      asked: [], writes: new Map(), stores: new Map(), undo: [], line: lineOf($(db).meta.name), after: null, turn: null });
    $(tx).line.push(tx);
    $(db).open.add(tx);
    later(() => { $(tx).active = false; go(tx); });   // (what the page asks for in this same task comes first)
    return tx;
  };
  const finished = (tx) => {
    const s = $(tx);
    s.over = true; s.active = false;
    if (s.turn) { s.turn.done(); s.turn = null; }
    s.line.splice(s.line.indexOf(tx), 1);
    $(s.db).open.delete(tx);
    for (const other of [...s.line]) go(other);
  };
  const giveUp = (tx, error) => {
    const s = $(tx);
    if (s.over) return;
    s.error = error;
    s.writes.clear();
    const left = s.asked.splice(0);
    if (s.now) left.unshift(s.now);
    for (const undo of s.undo.reverse()) undo();
    s.undo = [];
    s.over = true; s.active = false;
    later(() => {
      for (const { r } of left) if (!$(r).done) { settle(r, undefined, err('AbortError', 'The transaction was aborted.')); fire(r, new Event('error', { bubbles: true, cancelable: true }), [tx, s.db]); }
      finished(tx);
      fire(tx, new Event('abort', { bubbles: true }), [s.db]);
      s.after?.(false);
    });
  };
  // On with what's been asked for, one at a time; with nothing more, it commits.
  const go = async (tx) => {
    const s = $(tx);
    if (s.busy || s.over || s.active || !(s.started ||= canStart(tx))) return;
    s.busy = true;
    if (!s.turn && s.mode !== 'versionchange' && s.asked.length) {   // (that one has it all since before it began)
      let mine;
      try { mine = await turn($(s.db).meta.name, s.mode === 'readwrite' ? 1 : 0, s.scope, () => s.over); }
      catch (e) { giveUp(tx, err('UnknownError', 'The database could not be used.')); return; }
      if (s.over) { mine?.done(); return; }
      s.turn = mine;
      const now = mine.meta, { meta } = $(s.db);
      if (!now || now.id !== meta.id || now.version !== meta.version) {
        giveUp(tx, err('AbortError', 'The database was changed elsewhere.'));
        later(() => {
          if (!$(s.db).closed) fire(s.db, new IDBVersionChangeEvent('versionchange', { oldVersion: meta.version, newVersion: now ? now.version : null }), []);
          s.db.close();
        });
        return;
      }
    }
    const next = s.asked.shift();
    if (!next) {
      s.committing = true;
      try {
        const changes = [];
        for (const o of s.writes.values()) o.changes(changes);
        if (s.meta_changed) changes.push(['S', 'm', s.meta_changed(), utf8.encode(JSON.stringify($(s.db).meta))]);
        if (changes.length) await kept.write(changes);
      } catch (e) { s.busy = false; s.committing = false; giveUp(tx, e instanceof DOMException && e.name === 'QuotaExceededError' ? e : err('UnknownError', 'The changes could not be kept.')); return; }
      later(() => {
        finished(tx);
        fire(tx, new Event('complete'), []);
        s.after?.(true);
      });
      return;
    }
    s.now = next;
    let result, error = null;
    try { result = await next.work(); }
    catch (e) { error = e instanceof DOMException ? e : err('UnknownError', String(e)); }
    if (s.over) return;
    later(() => {
      if (s.over) return;
      const { r } = next;
      settle(r, result, error);
      s.now = null;
      s.active = !s.committing;
      const event = error ? new Event('error', { bubbles: true, cancelable: true }) : new Event('success');
      const { ok, threw } = fire(r, event, [tx, s.db]);
      // (Its handlers' promises too: they may ask for more. Then it's on to the next.)
      later(() => {
        s.active = false; s.busy = false;
        if (s.over) return;
        if (threw) giveUp(tx, err('AbortError', 'An event handler threw.'));
        else if (error && ok) giveUp(tx, error);
        else go(tx);
      });
    });
  };
  const alive = (tx, write) => {
    const s = $(tx);
    if (!s.active) bad('TransactionInactiveError', s.over || s.committing ? 'The transaction has finished.' : 'The transaction is not active.');
    if (write && s.mode === 'readonly') bad('ReadOnlyError', 'The transaction is read-only.');
  };
  const enqueue = (tx, source, work, again) => {
    const r = again || request(IDBRequest, source, tx);
    if (again) { const q = $(again); q.done = false; q.result = undefined; q.error = null; }
    $(tx).asked.push({ r, work });
    return r;
  };
)JS"
R"JS(
  // ── Stores and indexes ──
  const indexKeys = (index, value) => {
    const at = along(value, index.keyPath);
    if (at === undefined) return [];
    if (index.multiEntry && Array.isArray(at)) return [...new Set(at.map((x) => encodeKey(x)).filter((k) => k !== null))];
    const k = encodeKey(at);
    return k === null ? [] : [k];
  };
  const dropFromIndexes = async (tx, meta, key, bytes) => {
    const all = Object.values(meta.indexes);
    if (!all.length || bytes === null) return;
    const value = decodeValue(bytes);
    for (const ix of all) for (const k of indexKeys(ix, value)) over(tx, spaceOf($(tx).db, meta, ix)).set(k + key, null);
  };
  const addToIndex = async (tx, meta, ix, key, value) => {
    const o = over(tx, spaceOf($(tx).db, meta, ix)), keys = indexKeys(ix, value);
    if (ix.unique) for (const k of keys) { const there = await o.range(k, k + '\xFF', false, 1, true); if (there.length && there[0][0] !== k + key) throw err('ConstraintError', "Unable to add key to index '" + ix.name + "': at least one key does not satisfy the uniqueness requirements."); }
    return () => { for (const k of keys) o.set(k + key, new Uint8Array(0)); };
  };
  const checkStore = (o) => { const s = $(o); if (s.gone) bad('InvalidStateError', 'The object store or index has been deleted.'); if ($(s.tx).over && !$(s.tx).active) bad('TransactionInactiveError', 'The transaction has finished.'); return s; };
  // An index's record: its key, then the store's.
  const split = (s) => { const at = { i: 0 }; decodeKey(s, at); return [s.slice(0, at.i), s.slice(at.i)]; };

  const place = (value, wanted, op) => function put(v, key) {
    const s = checkStore(this), { tx, meta } = s;
    if (!arguments.length) throw new TypeError('1 argument required, but only 0 present.');
    alive(tx, true);
    const inline = meta.keyPath !== null;
    if (inline && key !== undefined) bad('DataError', 'The object store uses in-line keys and the key parameter was provided.');
    if (!inline && !meta.auto && key === undefined) bad('DataError', 'The object store uses out-of-line keys and has no key generator and the key parameter was not provided.');
    let k = key === undefined ? null : toKey(key);
    const t = $(tx);
    t.active = false;   // (a getter in the value can't ask for anything)
    let copy;
    try { copy = structuredClone(v); } finally { t.active = true; }
    if (inline) {
      const at = along(copy, meta.keyPath);
      if (at !== undefined) k = toKey(at);
      else if (!meta.auto) bad('DataError', "Evaluating the object store's key path did not yield a value.");
      else if (!canPutAt(copy, meta.keyPath)) bad('DataError', "A generated key could not be inserted into the value.");
    }
    return enqueue(tx, this, async () => {
      const space = over(tx, spaceOf(t.db, meta));
      if (meta.auto) {
        const gen = over(tx, $(t.db).meta.id + '/g'), slot = '\x10' + number(meta.id), was = await gen.get(slot);
        const next = was === null ? 1 : Number(text.decode(was));
        if (k === null) {
          if (next > 2 ** 53) throw err('ConstraintError', 'The key generator has no more keys.');
          k = toKey(next);
          if (inline) putAt(copy, meta.keyPath, next);
          gen.set(slot, utf8.encode(String(next + 1)));
        } else if (k.charCodeAt(0) === 0x10) { const n = Math.floor(Math.min(keyFrom(k), 2 ** 53)); if (n >= next) gen.set(slot, utf8.encode(String(n + 1))); }
      }
      const bytes = await encodeValue(copy), all = Object.values(meta.indexes);
      const was = op === 'add' || all.length ? await space.get(k) : null;
      if (op === 'add' && was !== null) throw err('ConstraintError', 'Key already exists in the object store.');
      const adds = [];
      for (const ix of all) adds.push(await addToIndex(tx, meta, ix, k, copy));
      await dropFromIndexes(tx, meta, k, was);
      for (const add of adds) add();
      space.set(k, bytes);
      return keyFrom(k);
    });
  };
  // What both a store and an index are asked for: `of` gives the records' space, and for an index its store's.
  const parts = (o) => { const s = $(o); if (s.store) { const m = $(s.store); if (s.gone || m.gone) bad('InvalidStateError', 'The index or its object store has been deleted.'); return { tx: m.tx, store: m.meta, index: s.meta }; } checkStore(o); return { tx: s.tx, store: s.meta, index: null }; };
  // Records as [key, primary key, value's bytes]. unique: the first of each key.
  const read = async ({ tx, store, index }, lo, hi, { reverse = false, limit = 0, keys_only = false, unique = false } = {}) => {
    const db = $(tx).db, main = over(tx, spaceOf(db, store));
    if (!index) return (await main.range(lo, hi, reverse, limit, keys_only)).map(([k, v]) => [k, k, v]);
    const space = over(tx, spaceOf(db, store, index));
    let found = [];
    if (!unique) found = (await space.range(lo, hi, reverse, limit, true)).map(([k]) => split(k));
    else while (!(limit && found.length >= limit)) {
      let [one] = await space.range(lo, hi, reverse, 1, true);
      if (!one) break;
      const [k] = split(one[0]);
      if (reverse) { [one] = await space.range(k, k + '\xFF', false, 1, true); hi = k; } else lo = k + '\xFF';   // (the least of its records, both ways)
      found.push(split(one[0]));
    }
    const values = keys_only ? null : await main.many(found.map(([, p]) => p));
    return found.map(([k, p], i) => [k, p, values && values[i]]);
  };
  const reading = {
    get(q) { const p = parts(this); alive(p.tx); const [lo, hi] = bounds(q, true); return enqueue(p.tx, this, async () => { const [r] = await read(p, lo, hi, { limit: 1 }); return r ? decodeValue(r[2]) : undefined; }); },
    getKey(q) { const p = parts(this); alive(p.tx); const [lo, hi] = bounds(q, true); return enqueue(p.tx, this, async () => { const [r] = await read(p, lo, hi, { limit: 1, keys_only: true }); return r ? keyFrom(r[1]) : undefined; }); },
    getAll(q, count) { const p = parts(this); alive(p.tx); const [lo, hi] = bounds(q), limit = amount(count); return enqueue(p.tx, this, async () => (await read(p, lo, hi, { limit })).map((r) => decodeValue(r[2]))); },
    getAllKeys(q, count) { const p = parts(this); alive(p.tx); const [lo, hi] = bounds(q), limit = amount(count); return enqueue(p.tx, this, async () => (await read(p, lo, hi, { limit, keys_only: true })).map((r) => keyFrom(r[1]))); },
    count(q) { const p = parts(this); alive(p.tx); const [lo, hi] = bounds(q); return enqueue(p.tx, this, () => over(p.tx, spaceOf($(p.tx).db, p.store, p.index)).count(lo, hi)); },
    openCursor(q, direction = 'next') { return cursor(this, q, direction, IDBCursorWithValue); },
    openKeyCursor(q, direction = 'next') { return cursor(this, q, direction, IDBCursor); },
  };
  class IDBObjectStore {
    constructor() { onlyMine(); }
    get name() { return $(this).name; }
    set name(v) {
      const s = checkStore(this), { tx, meta } = s, all = $($(tx).db).meta.stores;
      v = String(v);
      if ($(tx).mode !== 'versionchange') bad('InvalidStateError', 'A store is renamed in a version change only.');
      alive(tx);
      if (v === s.name) return;
      if (Object.hasOwn(all, v)) bad('ConstraintError', 'An object store with the specified name already exists.');
      const was = s.name;
      delete all[was]; all[v] = meta; s.name = v;
      $(tx).undo.push(() => { delete all[v]; all[was] = meta; s.name = was; });
    }
    get keyPath() { const p = $(this).meta.keyPath; return Array.isArray(p) ? p.slice() : p; }
    get autoIncrement() { return $(this).meta.auto; }
    get transaction() { return $(this).tx; }
    get indexNames() { return names(Object.keys($(this).meta.indexes)); }
    delete(q) {
      const { tx, meta } = checkStore(this);
      alive(tx, true);
      const [lo, hi] = bounds(q, true);
      return enqueue(tx, this, async () => {
        const o = over(tx, spaceOf($(tx).db, meta));
        for (const [k, v] of await o.range(lo, hi, false, 0, !Object.keys(meta.indexes).length)) { await dropFromIndexes(tx, meta, k, v); o.set(k, null); }
      });
    }
    clear() {
      const { tx, meta } = checkStore(this);
      alive(tx, true);
      return enqueue(tx, this, async () => { for (const ix of [null, ...Object.values(meta.indexes)]) over(tx, spaceOf($(tx).db, meta, ix)).empty(); });
    }
    index(name) {
      const s = $(this);
      if (s.gone || $(s.tx).over) bad('InvalidStateError', 'The transaction has finished.');
      name = String(name);
      if (!Object.hasOwn(s.meta.indexes, name)) bad('NotFoundError', 'The specified index was not found.');
      const ix = s.meta.indexes[name];
      let o = s.indexes.get(ix);
      if (!o) s.indexes.set(ix, o = make(IDBIndex, { store: this, meta: ix, gone: false }));
      return o;
    }
    createIndex(name, keyPath, o = {}) {
      const s = checkStore(this), { tx, meta } = s;
      name = String(name);
      keyPath = Array.isArray(keyPath) ? keyPath.map(String) : String(keyPath);
      if ($(tx).mode !== 'versionchange') bad('InvalidStateError', 'An index is made in a version change only.');
      alive(tx);
      if (Object.hasOwn(meta.indexes, name)) bad('ConstraintError', 'An index with the specified name already exists.');
      if (!validPath(keyPath)) bad('SyntaxError', 'The keyPath argument contains an invalid key path.');
      if (Array.isArray(keyPath) && o?.multiEntry) bad('InvalidAccessError', 'The keyPath argument was an array and the multiEntry option is true.');
      const ix = meta.indexes[name] = { id: $($(tx).db).meta.next++, name, keyPath, unique: !!o?.unique, multiEntry: !!o?.multiEntry };
      $(tx).undo.push(() => { delete meta.indexes[ix.name]; });
      // The records already there, unless it's gone again by then.
      $(tx).asked.push({ r: request(IDBRequest, this, tx), work: async () => {
        if (meta.indexes[ix.name] !== ix) return;
        for (const [k, v] of await over(tx, spaceOf($(tx).db, meta)).range('', '', false, 0, false)) {
          try { (await addToIndex(tx, meta, ix, k, decodeValue(v)))(); } catch (e) { giveUp(tx, e); return; }
        }
      } });
      return this.index(name);
    }
    deleteIndex(name) {
      const { tx, meta, indexes } = checkStore(this);
      name = String(name);
      if ($(tx).mode !== 'versionchange') bad('InvalidStateError', 'An index is deleted in a version change only.');
      alive(tx);
      if (!Object.hasOwn(meta.indexes, name)) bad('NotFoundError', 'The specified index was not found.');
      const ix = meta.indexes[name], made = indexes.get(ix);
      delete meta.indexes[name];
      if (made) $(made).gone = true;
      $(tx).undo.push(() => { meta.indexes[name] = ix; });
      $(tx).asked.push({ r: request(IDBRequest, this, tx), work: async () => over(tx, spaceOf($(tx).db, meta, ix)).empty() });
    }
  }
  const { get, getKey, getAll, getAllKeys, count, openCursor, openKeyCursor } = reading;
  const methods = (C, o) => { for (const [k, value] of Object.entries(o)) Object.defineProperty(C.prototype, k, { value, writable: true, enumerable: true, configurable: true }); };
  methods(IDBObjectStore, { get, getKey, getAll, getAllKeys, count, openCursor, openKeyCursor, put: place(0, 0, 'put'), add: Object.defineProperty(place(0, 0, 'add'), 'name', { value: 'add' }) });
  class IDBIndex {
    constructor() { onlyMine(); }
    get name() { return $(this).meta.name; }
    set name(v) {
      const s = $(this), all = $(s.store).meta.indexes, { tx } = parts(this), was = s.meta.name;
      v = String(v);
      if ($(tx).mode !== 'versionchange') bad('InvalidStateError', 'An index is renamed in a version change only.');
      alive(tx);
      if (v === was) return;
      if (Object.hasOwn(all, v)) bad('ConstraintError', 'An index with the specified name already exists.');
      delete all[was]; all[v] = s.meta; s.meta.name = v;
      $(tx).undo.push(() => { delete all[v]; all[was] = s.meta; s.meta.name = was; });
    }
    get objectStore() { return $(this).store; }
    get keyPath() { const p = $(this).meta.keyPath; return Array.isArray(p) ? p.slice() : p; }
    get multiEntry() { return $(this).meta.multiEntry; }
    get unique() { return $(this).meta.unique; }
  }
  methods(IDBIndex, { get, getKey, getAll, getAllKeys, count, openCursor, openKeyCursor });

  // ── Cursors ──
  const AHEAD = 64;   // (records read at once, as they're likely to be asked for)
  const cursor = (source, q, direction, C) => {
    const p = parts(source);
    alive(p.tx);
    if (!['next', 'nextunique', 'prev', 'prevunique'].includes(direction = String(direction))) throw new TypeError("The provided value '" + direction + "' is not a valid enum value of type IDBCursorDirection.");
    const [lo, hi] = bounds(q), c = { p, source, direction, lo, hi, reverse: direction.startsWith('prev'), unique: direction.endsWith('unique') && !!p.index, keys_only: C === IDBCursor, ahead: [], at: null, value: undefined, ready: false, seen: 0, r: null, C, self: null };
    c.self = make(C, c);
    c.r = enqueue(p.tx, source, () => advance(c, 1, null));
    return c.r;
  };
  // To the `n`th from here (`until`: tells one far enough).
  const advance = async (c, n, until) => {
    const writes = () => { let k = 0; for (const o of $(c.p.tx).writes.values()) k += o.now.size + (o.emptied ? 1e9 : 0); return k; };
    if (c.ahead.length && c.seen !== writes()) c.ahead = [];   // (written to since: read again)
    for (;;) {
      if (!c.ahead.length) {
        let { lo, hi } = c;
        if (c.at) {
          const [k, pk] = c.at, here = c.p.index ? (c.unique ? k : k + pk) : k;
          if (c.reverse) hi = here; else lo = here + (c.unique || !c.p.index ? '\xFF' : '\0');
        }
        c.ahead = await read(c.p, lo, hi, { reverse: c.reverse, limit: c.at ? AHEAD : n === 1 && !until ? 1 : AHEAD, keys_only: c.keys_only, unique: c.unique });
        c.seen = writes();
        if (!c.ahead.length) { c.at = null; c.value = undefined; return null; }
      }
      const one = c.ahead.shift();
      c.at = one;
      if (until ? until(one) : --n <= 0) break;
    }
    c.value = c.keys_only ? undefined : decodeValue(c.at[2]);
    c.key = keyFrom(c.at[0]); c.primary = c.p.index ? keyFrom(c.at[1]) : c.key;
    c.ready = true;
    return c.self;
  };
  const moving = (self) => {
    const c = $(self);
    parts(c.source); alive(c.p.tx);
    if (!c.ready) bad('InvalidStateError', 'The cursor is being iterated or has iterated past its end.');
    return c;
  };
  const move = (c, n, until) => { c.ready = false; enqueue(c.p.tx, c.source, () => advance(c, n, until), c.r); };
  class IDBCursor {
    constructor() { onlyMine(); }
    get source() { return $(this).source; }
    get direction() { return $(this).direction; }
    get key() { return $(this).key; }
    get primaryKey() { return $(this).primary; }
    get request() { return $(this).r; }
    advance(n) { n = Number(n); if (!(n >= 1 && n <= 4294967295)) throw new TypeError('A count argument with value 0 (zero) was supplied, must be greater than 0.'); move(moving(this), Math.floor(n), null); }
    continue(key) {
      const c = moving(this);
      if (key === undefined) { move(c, 1, null); return; }
      const k = toKey(key), at = c.at[0];
      if (c.reverse ? k >= at : k <= at) bad('DataError', 'The parameter is ' + (c.reverse ? 'greater' : 'less') + " than or equal to this cursor's position.");
      move(c, 1, c.reverse ? (r) => r[0] <= k : (r) => r[0] >= k);
    }
    continuePrimaryKey(key, primary) {
      const c = moving(this);
      if (!c.p.index || c.unique) bad('InvalidAccessError', "The cursor's source or direction doesn't allow this.");
      const k = toKey(key), p = toKey(primary), [at, pk] = c.at, far = c.reverse ? (r) => r[0] < k || (r[0] === k && r[1] <= p) : (r) => r[0] > k || (r[0] === k && r[1] >= p);
      if (far([at, pk])) bad('DataError', "The parameters are not past this cursor's position.");
      move(c, 1, far);
    }
    update(value) {
      const c = $(this);
      alive(c.p.tx, true); moving(this);
      if (c.keys_only) bad('InvalidStateError', 'The cursor has no value.');
      const store = c.p.index ? $(c.source).store : c.source, { meta } = $(store);
      if (meta.keyPath !== null) {
        const at = along(value, meta.keyPath);
        if (at === undefined || encodeKey(at) !== c.at[1]) bad('DataError', "The effective object store of this cursor uses in-line keys and evaluating the key path of the value parameter results in a different value than the cursor's effective key.");
        return $put.call(store, value);
      }
      return $put.call(store, value, c.primary);
    }
    delete() {
      const c = $(this);
      alive(c.p.tx, true); moving(this);
      if (c.keys_only) bad('InvalidStateError', 'The cursor has no value.');
      const store = c.p.index ? $(c.source).store : c.source;
      return $delete.call(store, c.primary);
    }
  }
  const $put = IDBObjectStore.prototype.put, $delete = IDBObjectStore.prototype.delete;
  class IDBCursorWithValue extends IDBCursor { get value() { return $(this).value; } }
)JS"
R"JS(
  // ── Databases ──
  const connections = new Map();   // name -> those open
  const connected = (name) => { let s = connections.get(name); if (!s) connections.set(name, s = new Set()); return s; };
  class IDBDatabase extends EventTarget {
    constructor() { onlyMine(); super(); }
    get name() { return $(this).meta.name; }
    get version() { return $(this).meta.version; }
    get objectStoreNames() { return names(Object.keys($(this).meta.stores)); }
    transaction(scope, mode = 'readonly', o) {
      const s = $(this);
      if (s.upgrade && !$(s.upgrade).over) bad('InvalidStateError', 'A version change transaction is running.');
      if (s.closed) bad('InvalidStateError', 'The database connection is closing.');
      const list = [...new Set(typeof scope === 'string' ? [scope] : typeof scope?.[Symbol.iterator] === 'function' ? Array.from(scope, String) : [String(scope)])];
      for (const n of list) if (!Object.hasOwn(s.meta.stores, n)) bad('NotFoundError', 'One of the specified object stores was not found.');
      if (!list.length) bad('InvalidAccessError', 'The storeNames parameter was empty.');
      if (mode !== 'readonly' && mode !== 'readwrite') throw new TypeError("The mode provided ('" + mode + "') is not one of 'readonly' or 'readwrite'.");
      return begin(this, list, mode, o?.durability ?? 'default');
    }
    createObjectStore(name, o) {
      const s = $(this), tx = s.upgrade;
      if (!tx || $(tx).over) bad('InvalidStateError', 'The database is not running a version change transaction.');
      alive(tx);
      name = String(name); o = o ?? {};
      let keyPath = o.keyPath ?? null;
      if (keyPath !== null) keyPath = Array.isArray(keyPath) ? keyPath.map(String) : String(keyPath);
      if (keyPath !== null && !validPath(keyPath)) bad('SyntaxError', 'The keyPath option is not a valid key path.');
      if (Object.hasOwn(s.meta.stores, name)) bad('ConstraintError', 'An object store with the specified name already exists.');
      if (o.autoIncrement && (keyPath === '' || Array.isArray(keyPath))) bad('InvalidAccessError', 'The autoIncrement option was set but the keyPath option was empty or an array.');
      const meta = s.meta.stores[name] = { id: s.meta.next++, keyPath, auto: !!o.autoIncrement, indexes: {} };
      $(tx).undo.push(() => { for (const [n, m] of Object.entries(s.meta.stores)) if (m === meta) delete s.meta.stores[n]; });
      return storeOf(tx, name, meta);
    }
    deleteObjectStore(name) {
      const s = $(this), tx = s.upgrade;
      if (!tx || $(tx).over) bad('InvalidStateError', 'The database is not running a version change transaction.');
      alive(tx);
      name = String(name);
      if (!Object.hasOwn(s.meta.stores, name)) bad('NotFoundError', 'The specified object store was not found.');
      const meta = s.meta.stores[name], made = $(tx).stores.get(meta);
      delete s.meta.stores[name];
      if (made) $(made).gone = true;
      $(tx).undo.push(() => { s.meta.stores[name] = meta; });
      $(tx).asked.push({ r: request(IDBRequest, null, tx), work: async () => {
        for (const ix of [null, ...Object.values(meta.indexes)]) over(tx, spaceOf(this, meta, ix)).empty();
        over(tx, s.meta.id + '/g').set('\x10' + number(meta.id), null);
      } });
    }
    close() { const s = $(this); s.closed = true; closing(this); }
  }
  handlers(IDBDatabase, 'abort', 'close', 'error', 'versionchange');
  const closing = (db) => { const s = $(db); if (!s.closed || s.open.size) return; connected(s.meta.name).delete(db); for (const f of s.gone.splice(0)) f(); };

  // Opening and deleting a database of one name: one at a time, in order.
  const doors = new Map();
  const inTurn = (name, work) => { const p = (doors.get(name) || Promise.resolve()).then(work, work); doors.set(name, p); return p; };
  const later1 = () => new Promise((ok) => later(ok));
  const metaOf = async (name) => { const [b] = await kept.many('m', [toKey(name)]); return b === null ? null : JSON.parse(text.decode(b)); };
  // The others there closed, so that its version may change: asked to, and waited for.
  const alone = async (r, name, from, to) => {
    const others = [...connected(name)];
    for (const db of others) if (!$(db).closed) fire(db, new IDBVersionChangeEvent('versionchange', { oldVersion: from, newVersion: to }), []);
    await later1();
    const left = others.filter((db) => connected(name).has(db));
    if (!left.length) return;
    if (left.some((db) => !$(db).closed)) fire(r, new IDBVersionChangeEvent('blocked', { oldVersion: from, newVersion: to }), []);
    await Promise.all(left.map((db) => new Promise((ok) => { if (connected(name).has(db)) $(db).gone.push(ok); else ok(); })));
  };
  const answer = (r, result, error) => { settle(r, result, error); fire(r, error ? new Event('error', { bubbles: true, cancelable: true }) : new Event('success'), []); };
  class IDBFactory {
    constructor() { onlyMine(); }
    open(name, version) {
      $(this);
      if (!arguments.length) throw new TypeError('1 argument required, but only 0 present.');
      name = String(name);
      if (version !== undefined) { version = Math.trunc(Number(version)); if (!(version >= 1 && version <= Number.MAX_SAFE_INTEGER)) throw new TypeError('The version provided must not be 0.'); }
      const r = request(IDBOpenDBRequest, null, null);
      inTurn(name, async () => {
        let meta;
        try { meta = await metaOf(name); } catch (e) { await later1(); answer(r, undefined, err('UnknownError', 'The database could not be opened.')); return; }
        let from = meta ? meta.version : 0, to = version ?? (from || 1), mine = null;
        if (to > from) {
          await alone(r, name, from, to);
          try { mine = await turn(name, 2, [], () => false); } catch (e) { answer(r, undefined, err('UnknownError', 'The database could not be opened.')); return; }
          // (Another tab, or a worker, may have done it meanwhile.)
          meta = mine.meta; from = meta ? meta.version : 0; to = version ?? (from || 1);
          if (to <= from) mine.done();
        }
        if (to < from) { await later1(); answer(r, undefined, err('VersionError', 'The requested version (' + to + ') is less than the existing version (' + from + ').')); return; }
        meta ??= { id: 'd' + crypto.randomUUID().replaceAll('-', ''), name, version: 0, next: 1, stores: {} };
        const db = make(IDBDatabase, { meta, open: new Set(), closed: false, gone: [], upgrade: null });
        connected(name).add(db);
        await later1();
        if (to === from) { answer(r, db, null); return; }
        // A version change: its transaction has every store, and all it does or nothing is kept.
        meta.version = to;
        const s = $(r);
        let over_now;
        const whole = new Promise((ok) => { over_now = ok; });
        const tx = begin(db, [], 'versionchange');
        $(tx).undo.push(() => { meta.version = from; });
        $(tx).meta_changed = () => toKey(name);
        $(tx).after = over_now;
        $(tx).turn = mine;
        $(db).upgrade = s.tx = tx;
        settle(r, db, null);
        const { threw } = fire(r, new IDBVersionChangeEvent('upgradeneeded', { oldVersion: from, newVersion: to }), []);
        if (threw) giveUp(tx, err('AbortError', 'An event handler threw.'));
        const ok = await whole;
        s.tx = null; $(db).upgrade = null;
        if (ok && !$(db).closed) { answer(r, db, null); return; }
        $(db).closed = true; closing(db);
        answer(r, undefined, err('AbortError', ok ? 'The connection was closed.' : 'The version change was aborted.'));
      });
      return r;
    }
    deleteDatabase(name) {
      $(this);
      name = String(name);
      const r = request(IDBOpenDBRequest, null, null);
      inTurn(name, async () => {
        try {
          const meta = await metaOf(name), from = meta ? meta.version : 0;
          if (meta) {
            await alone(r, name, from, null);
            const mine = await turn(name, 2, [], () => false);
            try { if (mine.meta) await kept.write([['P', mine.meta.id + '/'], ['D', 'm', toKey(name)]]); } finally { mine.done(); }
          }
          await later1();
          settle(r, undefined, null);
          fire(r, new IDBVersionChangeEvent('success', { oldVersion: from, newVersion: null }), []);
        } catch (e) { await later1(); answer(r, undefined, err('UnknownError', 'The database could not be deleted.')); }
      });
      return r;
    }
    async databases() { $(this); return (await kept.range('m', '', '', false, 0, false)).list.map(([, v]) => { const m = JSON.parse(text.decode(v)); return { name: m.name, version: m.version }; }); }
    cmp(a, b) { $(this); const x = toKey(a), y = toKey(b); return x < y ? -1 : x > y ? 1 : 0; }
  }

  const all = { IDBFactory, IDBDatabase, IDBObjectStore, IDBIndex, IDBCursor, IDBCursorWithValue, IDBKeyRange, IDBRequest, IDBOpenDBRequest, IDBTransaction, IDBVersionChangeEvent };
  for (const [name, C] of Object.entries(all)) {
    Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
  }
  const factory = make(IDBFactory, {});
  Object.defineProperty(global, 'indexedDB', { get: Object.getOwnPropertyDescriptor({ get indexedDB() { return factory; } }, 'indexedDB').get, enumerable: true, configurable: true });
})(globalThis);
)JS";
}  // namespace fbx::xweb
