// Parts of the language simplest written in itself, run in each engine as it's made:
// ES2023's copying array methods, ES2024's well-formed strings, ES2025's iterator
// helpers, Set methods and RegExp.escape, Array.fromAsync, and Uint8Array's base64 and hex.
// (From "prelude": their source is shown as native code's.)

namespace fbx::xweb::js {

extern const char* const kEsPrelude;

const char* const kEsPrelude = R"JS(
(function (global) {
  'use strict';
  const { apply, ownKeys } = Reflect, { defineProperty, getOwnPropertyDescriptor, getPrototypeOf, create } = Object;
  const { trunc, min, max } = Math, fromCode = String.fromCharCode, isArray = Array.isArray;
  const listSort = Array.prototype.sort, NativeSet = Set, AP = Array.prototype, WM = WeakMap;
  const wmGet = WeakMap.prototype.get, wmSet = WeakMap.prototype.set;
  const bigInt = typeof BigInt === 'function' ? BigInt : null;
  const iteratorKey = Symbol.iterator, asyncKey = Symbol.asyncIterator, tagKey = Symbol.toStringTag;
  // An object's methods, as a built-in's: there, but not listed.
  const add = (to, methods) => {
    for (const key of ownKeys(methods)) {
      const d = getOwnPropertyDescriptor(methods, key);
      d.enumerable = false;
      defineProperty(to, key, d);
    }
  };
  const obj = v => { if (v === null || v === undefined) throw new TypeError('not an object: ' + v); return Object(v); };
  const isObj = v => (typeof v === 'object' && v !== null) || typeof v === 'function';
  const int = v => { v = trunc(+v); return v === v ? v + 0 : 0; };
  const len = o => min(max(int(o.length), 0), 9007199254740991);
  const from = (v, n) => { v = int(v); return v < 0 ? max(n + v, 0) : min(v, n); };
  const put = (list, i, v) => { defineProperty(list, i, { value: v, writable: true, enumerable: true, configurable: true }); };
  const fits = n => { if (n > 4294967295) throw new RangeError('invalid array length'); return n; };
  const fn = (f, what) => { if (typeof f !== 'function') throw new TypeError(what + ' is not a function'); return f; };

  // ── Arrays, copied ──
  add(AP, {
    toReversed() {
      const o = obj(this), n = fits(len(o)), out = [];
      for (let i = 0; i < n; i++) put(out, i, o[n - 1 - i]);
      return out;
    },
    toSorted(compare) {
      if (compare !== undefined) fn(compare, 'the comparator');
      const o = obj(this), n = fits(len(o)), out = [];
      for (let i = 0; i < n; i++) put(out, i, o[i]);
      return apply(listSort, out, [compare]);
    },
    toSpliced(start, skipCount, ...items) {
      const o = obj(this), n = len(o), at = from(start, n), more = items.length;
      const skip = arguments.length === 0 ? 0 : arguments.length === 1 ? n - at : min(max(int(skipCount), 0), n - at);
      const total = n + more - skip;
      if (total > 9007199254740991) throw new TypeError('array too long');
      fits(total);
      const out = [];
      let i = 0;
      for (; i < at; i++) put(out, i, o[i]);
      for (let k = 0; k < more; k++) put(out, i++, items[k]);
      for (let k = at + skip; i < total; k++) put(out, i++, o[k]);
      return out;
    },
    with(index, value) {
      const o = obj(this), n = len(o), rel = int(index), at = rel >= 0 ? rel : n + rel;
      if (at >= n || at < 0) throw new RangeError('index out of range');
      fits(n);
      const out = [];
      for (let i = 0; i < n; i++) put(out, i, i === at ? value : o[i]);
      return out;
    },
  });
  if (!AP.copyWithin) add(AP, {
    copyWithin(target, start) {
      const o = obj(this), n = len(o), end = arguments.length > 2 ? arguments[2] : undefined;
      let to = from(target, n), at = from(start, n);
      const last = end === undefined ? n : from(end, n);
      let count = min(last - at, n - to), step = 1;
      if (at < to && to < at + count) { step = -1; at += count - 1; to += count - 1; }
      for (; count > 0; count--, at += step, to += step) {
        if (at in o) o[to] = o[at];
        else delete o[to];
      }
      return o;
    },
  });
  {
    const un = AP[Symbol.unscopables];
    if (un) for (const k of ['copyWithin', 'toReversed', 'toSorted', 'toSpliced']) un[k] = true;
  }
  if (!Array.fromAsync) {
    const fromAsync = async function (C, items, mapper, thisArg) {
      if (mapper !== undefined) fn(mapper, 'the mapper');
      const isC = typeof C === 'function' && (() => { try { Reflect.construct(Object, [], C); return true; } catch (e) { return false; } })();
      const usingAsync = items[asyncKey];
      if (usingAsync !== undefined && usingAsync !== null) fn(usingAsync, 'its async iterator');
      const using = usingAsync === undefined || usingAsync === null ? items[iteratorKey] : undefined;
      if (using !== undefined && using !== null) fn(using, 'its iterator');
      const put = (o, i, v) => { if (!Reflect.defineProperty(o, i, { value: v, writable: true, enumerable: true, configurable: true })) throw new TypeError('cannot add to the array'); };
      const method = usingAsync !== undefined && usingAsync !== null ? usingAsync : using;
      if (method !== undefined && method !== null) {
        const out = isC ? new C() : [];
        let i = 0;
        const source = method === usingAsync ? { [asyncKey]: () => apply(method, items, []) } : { [iteratorKey]: () => apply(method, items, []) };
        for await (const v of source) {
          put(out, i, mapper ? await apply(mapper, thisArg, [v, i]) : v);
          i++;
        }
        out.length = i;
        return out;
      }
      const o = obj(items), n = len(o), out = isC ? new C(n) : new Array(fits(n));
      for (let i = 0; i < n; i++) {
        let v = await o[i];
        if (mapper) v = await apply(mapper, thisArg, [v, i]);
        put(out, i, v);
      }
      out.length = n;
      return out;
    };
    add(Array, { fromAsync(items) { return fromAsync(this, items, arguments[1], arguments[2]); } });
  }

  // ── Typed arrays, copied ──
  const TA = getPrototypeOf(Uint8Array), TP = TA.prototype;
  const typedLen = getOwnPropertyDescriptor(TP, 'length').get, typedTag = getOwnPropertyDescriptor(TP, tagKey).get;
  const typedValues = TP.values, typedSort = TP.sort, makers = { __proto__: null };
  for (const name of ['Int8', 'Uint8', 'Uint8Clamped', 'Int16', 'Uint16', 'Int32', 'Uint32', 'Float32', 'Float64', 'BigInt64', 'BigUint64'])
    if (global[name + 'Array']) makers[name + 'Array'] = global[name + 'Array'];
  const typed = t => { apply(typedValues, t, []); return apply(typedLen, t, []); };   // (throws for what isn't one)
  const like = (t, n) => new makers[apply(typedTag, t, [])](n);
  add(TP, {
    toReversed() {
      const n = typed(this), out = like(this, n);
      for (let i = 0; i < n; i++) out[i] = this[n - 1 - i];
      return out;
    },
    toSorted(compare) {
      if (compare !== undefined) fn(compare, 'the comparator');
      const n = typed(this), out = like(this, n);
      for (let i = 0; i < n; i++) out[i] = this[i];
      return apply(typedSort, out, [compare]);
    },
    with(index, value) {
      const n = typed(this), rel = int(index), at = rel >= 0 ? rel : n + rel;
      const tag = apply(typedTag, this, []);
      value = tag === 'BigInt64Array' || tag === 'BigUint64Array' ? bigInt.asIntN(64, typeof value === 'number' ? (() => { throw new TypeError('not a BigInt'); })() : bigInt(value)) : +value;
      if (!(at >= 0 && at < apply(typedLen, this, []))) throw new RangeError('index out of range');
      const out = like(this, n);
      for (let i = 0; i < n; i++) out[i] = i === at ? value : this[i];
      return out;
    },
  });

  // ── Strings ──
  add(String.prototype, {
    isWellFormed() {
      const s = String(obj(this) && this);
      for (let i = 0; i < s.length; i++) {
        const c = s.charCodeAt(i);
        if (c < 0xD800 || c > 0xDFFF) continue;
        const d = c < 0xDC00 && i + 1 < s.length ? s.charCodeAt(i + 1) : 0;
        if (d < 0xDC00 || d > 0xDFFF) return false;
        i++;
      }
      return true;
    },
    toWellFormed() {
      const s = String(obj(this) && this);
      let out = '', start = 0;
      for (let i = 0; i < s.length; i++) {
        const c = s.charCodeAt(i);
        if (c < 0xD800 || c > 0xDFFF) continue;
        const d = c < 0xDC00 && i + 1 < s.length ? s.charCodeAt(i + 1) : 0;
        if (d >= 0xDC00 && d <= 0xDFFF) { i++; continue; }
        out += s.slice(start, i) + '�';
        start = i + 1;
      }
      return start ? out + s.slice(start) : s;
    },
  });
  add(RegExp, {
    escape(s) {
      if (typeof s !== 'string') throw new TypeError('RegExp.escape takes a string');
      const hex = (n, w) => { let h = n.toString(16); while (h.length < w) h = '0' + h; return h; };
      const control = { '\t': 't', '\n': 'n', '\v': 'v', '\f': 'f', '\r': 'r' };
      let out = '';
      for (let i = 0; i < s.length; i++) {
        const ch = s[i], c = s.charCodeAt(i);
        if (i === 0 && ((c >= 48 && c <= 57) || (c >= 65 && c <= 90) || (c >= 97 && c <= 122))) { out += '\\x' + hex(c, 2); continue; }
        if ('^$\\.*+?()[]{}|/'.includes(ch)) { out += '\\' + ch; continue; }
        if (control[ch]) { out += '\\' + control[ch]; continue; }
        const pair = c >= 0xD800 && c < 0xDC00 && i + 1 < s.length && s.charCodeAt(i + 1) >= 0xDC00 && s.charCodeAt(i + 1) <= 0xDFFF;
        if (pair) { out += ch + s[++i]; continue; }
        if (',-=<>#&!%:;@~\'`"'.includes(ch) || ch.trim() === '' || (c >= 0xD800 && c <= 0xDFFF)) out += c <= 0xFF ? '\\x' + hex(c, 2) : '\\u' + hex(c, 4);
        else out += ch;
      }
      return out;
    },
  });

  // ── A map's value, put in if it's missing ──
  for (const M of [Map, WM]) {
    const { get, set, has } = M.prototype;
    add(M.prototype, {
      getOrInsert(key, value) {
        if (apply(has, this, [key])) return apply(get, this, [key]);
        apply(set, this, [key, value]);
        return value;
      },
      getOrInsertComputed(key, make) {
        const had = apply(has, this, [key]);
        fn(make, 'what makes the value');
        if (had) return apply(get, this, [key]);
        const value = make(key);
        apply(set, this, [key, value]);
        return value;
      },
    });
  }

  // ── Numbers added up exactly, rounded once ──
  add(Math, {
    sumPrecise(items) {
      if (items === null || items === undefined) throw new TypeError('not iterable');
      // Parts that don't overlap, the smallest first (Shewchuk); in halves of 2^1000's
      // scale if they'd run over.
      const parts = [];
      let special = 0, odd = false, any = false, scale = 1;
      const plus = x => {
        let n = 0;
        for (let i = 0; i < parts.length; i++) {
          let y = parts[i];
          if ((x < 0 ? -x : x) < (y < 0 ? -y : y)) { const t = x; x = y; y = t; }
          const hi = x + y, lo = y - (hi - x);
          if (lo) parts[n++] = lo;
          x = hi;
        }
        parts.length = n;
        parts[n] = x;
      };
      for (const v of items) {
        if (typeof v !== 'number') throw new TypeError('not a number');
        if (v !== v || v === Infinity || v === -Infinity) { special += v; odd = true; }
        if (!Object.is(v, -0)) any = true;
        if (odd) continue;
        if (scale === 1 && (v > 1e290 || v < -1e290)) {
          scale = 2 ** -64;
          for (let i = 0; i < parts.length; i++) parts[i] *= scale;
        }
        plus(v * scale);
      }
      if (odd) return special;
      if (!any) return -0;
      let n = parts.length, hi = 0, lo = 0;
      if (n) hi = parts[--n];
      while (n > 0) {
        const x = hi, y = parts[--n];
        hi = x + y;
        lo = y - (hi - x);
        if (lo) break;
      }
      // (Halfway: what's below says which way.)
      if (n > 0 && ((lo < 0 && parts[n - 1] < 0) || (lo > 0 && parts[n - 1] > 0))) {
        const y = lo * 2, x = hi + y;
        if (y === x - hi) hi = x;
      }
      return hi / scale;
    },
  });

  // ── Sets ──
  {
    const SP = Set.prototype, has = SP.has, addTo = SP.add, del = SP.delete, values = SP.values;
    const size = getOwnPropertyDescriptor(SP, 'size').get, next = getPrototypeOf(new Set().values()).next;
    const record = o => {
      if (!isObj(o)) throw new TypeError('not a set');
      const n = +o.size;
      if (n !== n) throw new TypeError("the set's size is not a number");
      const count = int(n);
      if (count < 0) throw new RangeError("the set's size is negative");
      const h = fn(o.has, "the set's has"), k = fn(o.keys, "the set's keys");
      return { count, has: v => !!apply(h, o, [v]), keys() {
        const it = apply(k, o, []);
        if (!isObj(it)) throw new TypeError("the set's keys gave no iterator");
        const step = it.next;
        return { next() { const r = apply(step, it, []); if (!isObj(r)) throw new TypeError('not an iterator result'); return r; },
                 close() { const f = it.return; if (f !== undefined && f !== null) { const r = apply(f, it, []); if (!isObj(r)) throw new TypeError('not an object'); } } };
      } };
    };
    const each = s => { const it = apply(values, s, []); return () => apply(next, it, []); };
    const count = s => apply(size, s, []);
    const copy = s => { const out = new NativeSet(), step = each(s); for (let r; !(r = step()).done;) apply(addTo, out, [r.value]); return out; };
    add(SP, {
      union(other) {
        count(this);
        const keys = record(other).keys(), out = copy(this);
        for (let r; !(r = keys.next()).done;) apply(addTo, out, [r.value]);
        return out;
      },
      intersection(other) {
        const n = count(this), o = record(other), out = new NativeSet();
        if (n <= o.count) {
          const step = each(this);
          for (let r; !(r = step()).done;) if (o.has(r.value)) apply(addTo, out, [r.value]);
        } else {
          const keys = o.keys();
          for (let r; !(r = keys.next()).done;) { const v = r.value; if (apply(has, this, [v])) apply(addTo, out, [v]); }
        }
        return out;
      },
      difference(other) {
        const n = count(this), o = record(other), out = copy(this);
        if (n <= o.count) {
          const step = each(this);
          for (let r; !(r = step()).done;) if (o.has(r.value)) apply(del, out, [r.value]);
        } else {
          const keys = o.keys();
          for (let r; !(r = keys.next()).done;) apply(del, out, [r.value]);
        }
        return out;
      },
      symmetricDifference(other) {
        count(this);
        const keys = record(other).keys(), out = copy(this);
        for (let r; !(r = keys.next()).done;) {
          const v = r.value;
          if (apply(has, this, [v])) apply(del, out, [v]);
          else apply(addTo, out, [v]);
        }
        return out;
      },
      isSubsetOf(other) {
        const n = count(this), o = record(other);
        if (n > o.count) return false;
        const step = each(this);
        for (let r; !(r = step()).done;) if (!o.has(r.value)) return false;
        return true;
      },
      isSupersetOf(other) {
        const n = count(this), o = record(other);
        if (n < o.count) return false;
        const keys = o.keys();
        for (let r; !(r = keys.next()).done;) if (!apply(has, this, [r.value])) { keys.close(); return false; }
        return true;
      },
      isDisjointFrom(other) {
        const n = count(this), o = record(other);
        if (n <= o.count) {
          const step = each(this);
          for (let r; !(r = step()).done;) if (o.has(r.value)) return false;
        } else {
          const keys = o.keys();
          for (let r; !(r = keys.next()).done;) if (apply(has, this, [r.value])) { keys.close(); return false; }
        }
        return true;
      },
    });
  }

  // ── Iterator helpers ──
  if (typeof global.Iterator !== 'function') {
    const IP = getPrototypeOf(getPrototypeOf([][iteratorKey]()));
    const Iterator = function Iterator() {
      if (new.target === undefined || new.target === Iterator) throw new TypeError('Iterator is abstract');
    };
    defineProperty(Iterator, 'prototype', { value: IP, writable: false, enumerable: false, configurable: false });
    // (Accessors, for the web's sake: what sets one on an iterator of its own gets its own.)
    const weird = (key, value) => {
      const d = getOwnPropertyDescriptor({
        get [key]() { return value; },
        set [key](v) {
          if (!isObj(this)) throw new TypeError('not an object');
          if (this === IP) throw new TypeError('cannot be set');
          if (getOwnPropertyDescriptor(this, key)) this[key] = v;
          else defineProperty(this, key, { value: v, writable: true, enumerable: true, configurable: true });
        },
      }, key);
      defineProperty(IP, key, { get: d.get, set: d.set, enumerable: false, configurable: true });
    };
    weird(tagKey, 'Iterator');
    weird('constructor', Iterator);
    defineProperty(global, 'Iterator', { value: Iterator, writable: true, enumerable: false, configurable: true });

    const DONE = { done: true };
    const step = rec => {
      const r = apply(rec.next, rec.it, []);
      if (!isObj(r)) throw new TypeError('an iterator result is not an object');
      return r.done ? DONE : r.value;
    };
    const close = it => {
      const f = it.return;
      if (f === undefined || f === null) return;
      if (!isObj(apply(f, it, []))) throw new TypeError("an iterator's return gave no object");
    };
    const closing = (it, e) => { try { const f = it.return; if (f !== undefined && f !== null) apply(f, it, []); } catch (x) { } return e; };
    const direct = it => ({ it, next: it.next });
    const self = t => { if (!isObj(t)) throw new TypeError('not an iterator'); return t; };
    const callback = (it, f) => { if (typeof f !== 'function') throw closing(it, new TypeError('not a function')); return f; };
    const limit = (it, v) => {
      let n;
      try { n = +v; } catch (e) { throw closing(it, e); }
      if (n !== n) throw closing(it, new RangeError('not a number'));
      n = trunc(n);
      if (n < 0) throw closing(it, new RangeError('negative'));
      return n;
    };
    const guarded = (it, f, args) => { try { return apply(f, undefined, args); } catch (e) { throw closing(it, e); } };
    const flattenable = (v, strings) => {
      if (!isObj(v) && !(strings && typeof v === 'string')) throw new TypeError('not iterable');
      const m = v[iteratorKey];
      const it = m === undefined || m === null ? v : apply(fn(m, 'its iterator'), v, []);
      if (!isObj(it)) throw new TypeError('not an iterator');
      return direct(it);
    };

    // A helper is a generator behind an object of its own kind.
    const states = new WM();
    const helper = create(IP);
    const GP = getPrototypeOf(function* () { }).prototype, genNext = GP.next, genReturn = GP.return;
    add(helper, {
      next() {
        const st = apply(wmGet, states, [this]);
        if (!st) throw new TypeError('not an iterator helper');
        st.begun = true;
        return apply(genNext, st.gen, []);
      },
      return() {
        const st = apply(wmGet, states, [this]);
        if (!st) throw new TypeError('not an iterator helper');
        if (!st.begun) {   // (nothing of it has run: its source is closed for it)
          st.begun = true;
          apply(genReturn, st.gen, []);
          for (const it of st.sources) close(it);
          return { value: undefined, done: true };
        }
        return apply(genReturn, st.gen, []);
      },
    });
    defineProperty(helper, tagKey, { value: 'Iterator Helper', writable: false, enumerable: false, configurable: true });
    const made = (gen, ...sources) => {
      const o = create(helper);
      apply(wmSet, states, [o, { gen, begun: false, sources }]);
      return o;
    };
    function* mapping(rec, f) {
      for (let i = 0, v; (v = step(rec)) !== DONE; i++) {
        const out = guarded(rec.it, f, [v, i]);
        let on = false;
        try { yield out; on = true; } finally { if (!on) close(rec.it); }
      }
    }
    function* filtering(rec, f) {
      for (let i = 0, v; (v = step(rec)) !== DONE; i++) {
        if (!guarded(rec.it, f, [v, i])) continue;
        let on = false;
        try { yield v; on = true; } finally { if (!on) close(rec.it); }
      }
    }
    function* taking(rec, n) {
      for (; ;) {
        if (n === 0) return close(rec.it);
        n--;
        const v = step(rec);
        if (v === DONE) return;
        let on = false;
        try { yield v; on = true; } finally { if (!on) close(rec.it); }
      }
    }
    function* dropping(rec, n) {
      for (; n > 0; n--) if (step(rec) === DONE) return;
      for (let v; (v = step(rec)) !== DONE;) {
        let on = false;
        try { yield v; on = true; } finally { if (!on) close(rec.it); }
      }
    }
    function* flattening(rec, f) {
      for (let i = 0, v; (v = step(rec)) !== DONE; i++) {
        let inner;
        try { inner = flattenable(apply(f, undefined, [v, i]), false); } catch (e) { throw closing(rec.it, e); }
        for (; ;) {
          let w;
          try { w = step(inner); } catch (e) { throw closing(rec.it, e); }
          if (w === DONE) break;
          let on = false;
          try { yield w; on = true; } finally {
            if (!on) {
              try { close(inner.it); } catch (e) { throw closing(rec.it, e); }
              close(rec.it);
            }
          }
        }
      }
    }
    add(IP, {
      map(mapper) { const it = self(this); callback(it, mapper); return made(mapping(direct(it), mapper), it); },
      filter(predicate) { const it = self(this); callback(it, predicate); return made(filtering(direct(it), predicate), it); },
      take(count) { const it = self(this), n = limit(it, count); return made(taking(direct(it), n), it); },
      drop(count) { const it = self(this), n = limit(it, count); return made(dropping(direct(it), n), it); },
      flatMap(mapper) { const it = self(this); callback(it, mapper); return made(flattening(direct(it), mapper), it); },
      reduce(reducer) {
        const it = self(this);
        callback(it, reducer);
        const rec = direct(it);
        let acc, i = 0;
        if (arguments.length > 1) acc = arguments[1];
        else {
          acc = step(rec);
          if (acc === DONE) throw new TypeError('reduce of nothing with no first value');
          i = 1;
        }
        for (let v; (v = step(rec)) !== DONE; i++) acc = guarded(it, reducer, [acc, v, i]);
        return acc;
      },
      toArray() { const rec = direct(self(this)), out = []; for (let v, i = 0; (v = step(rec)) !== DONE; i++) put(out, i, v); return out; },
      forEach(f) { const it = self(this); callback(it, f); const rec = direct(it); for (let v, i = 0; (v = step(rec)) !== DONE; i++) guarded(it, f, [v, i]); },
      some(predicate) {
        const it = self(this);
        callback(it, predicate);
        const rec = direct(it);
        for (let v, i = 0; (v = step(rec)) !== DONE; i++) if (guarded(it, predicate, [v, i])) { close(it); return true; }
        return false;
      },
      every(predicate) {
        const it = self(this);
        callback(it, predicate);
        const rec = direct(it);
        for (let v, i = 0; (v = step(rec)) !== DONE; i++) if (!guarded(it, predicate, [v, i])) { close(it); return false; }
        return true;
      },
      find(predicate) {
        const it = self(this);
        callback(it, predicate);
        const rec = direct(it);
        for (let v, i = 0; (v = step(rec)) !== DONE; i++) if (guarded(it, predicate, [v, i])) { close(it); return v; }
        return undefined;
      },
    });
    const wrapped = new WM(), wrapProto = create(IP), hasInstance = Function.prototype[Symbol.hasInstance];
    const inner = t => { const r = apply(wmGet, wrapped, [t]); if (!r) throw new TypeError('not a wrapped iterator'); return r; };
    add(wrapProto, {
      next() { const r = inner(this); return apply(r.next, r.it, []); },
      return() {
        const { it } = inner(this), f = it.return;
        return f === undefined || f === null ? { value: undefined, done: true } : apply(f, it, []);
      },
    });
    function* joining(list) {
      for (const { o, open } of list) {
        const it = apply(open, o, []);
        if (!isObj(it)) throw new TypeError('not an iterator');
        const rec = direct(it);
        for (let v; (v = step(rec)) !== DONE;) {
          let on = false;
          try { yield v; on = true; } finally { if (!on) close(it); }
        }
      }
    }
    add(Iterator, {
      concat(...items) {
        const list = [];
        for (let i = 0; i < items.length; i++) {
          const o = items[i];
          if (!isObj(o)) throw new TypeError('not iterable');
          put(list, i, { o, open: fn(o[iteratorKey], 'its iterator') });
        }
        return made(joining(list));
      },
      from(o) {
        const rec = flattenable(o, true);
        if (apply(hasInstance, Iterator, [rec.it])) return rec.it;
        const w = create(wrapProto);
        apply(wmSet, wrapped, [w, rec]);
        return w;
      },
    });
  }

  // ── Bytes as text ──
  {
    const bytesOf = t => { if (apply(typedTag, t, []) !== 'Uint8Array') throw new TypeError('not a Uint8Array'); return t; };
    const standard = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/', urlSafe = standard.slice(0, 62) + '-_';
    const options = o => { if (o === undefined) return {}; if (!isObj(o)) throw new TypeError('the options are not an object'); return o; };
    const alphabet = o => {
      const a = o.alphabet;
      if (a !== undefined && a !== 'base64' && a !== 'base64url') throw new TypeError('no such alphabet');
      return a === 'base64url' ? urlSafe : standard;
    };
    add(Uint8Array.prototype, {
      toBase64() {
        bytesOf(this);
        const o = options(arguments[0]), k = alphabet(o), bare = !!o.omitPadding, n = typed(this);
        let out = '';
        for (let i = 0; i < n; i += 3) {
          const v = (this[i] << 16) | ((i + 1 < n ? this[i + 1] : 0) << 8) | (i + 2 < n ? this[i + 2] : 0);
          out += k[v >> 18] + k[(v >> 12) & 63] + (i + 1 < n ? k[(v >> 6) & 63] : bare ? '' : '=') + (i + 2 < n ? k[v & 63] : bare ? '' : '=');
        }
        return out;
      },
      toHex() {
        bytesOf(this);
        const n = typed(this), d = '0123456789abcdef';
        let out = '';
        for (let i = 0; i < n; i++) out += d[this[i] >> 4] + d[this[i] & 15];
        return out;
      },
    });
    add(Uint8Array, {
      fromHex(s) {
        if (typeof s !== 'string') throw new TypeError('not a string');
        if (s.length % 2) throw new SyntaxError('an odd number of digits');
        const out = new Uint8Array(s.length / 2);
        for (let i = 0; i < out.length; i++) {
          const a = '0123456789abcdef'.indexOf(s[2 * i].toLowerCase()), b = '0123456789abcdef'.indexOf(s[2 * i + 1].toLowerCase());
          if (a < 0 || b < 0) throw new SyntaxError('not a hex digit');
          out[i] = a * 16 + b;
        }
        return out;
      },
      fromBase64(s) {
        if (typeof s !== 'string') throw new TypeError('not a string');
        const o = options(arguments[1]), k = alphabet(o), last = o.lastChunkHandling === undefined ? 'loose' : o.lastChunkHandling;
        if (last !== 'loose' && last !== 'strict' && last !== 'stop-before-partial') throw new TypeError('no such lastChunkHandling');
        const out = [];
        let acc = 0, got = 0, pads = 0;
        const bad = why => { throw new SyntaxError(why); };
        for (let i = 0; i < s.length; i++) {
          const ch = s[i];
          if (ch === ' ' || ch === '\t' || ch === '\n' || ch === '\f' || ch === '\r') continue;
          if (ch === '=') { if (got < 2 || ++pads > 4 - got) bad('misplaced padding'); continue; }
          if (pads) bad('text after the padding');
          const v = k.indexOf(ch);
          if (v < 0) bad('not a base64 character');
          acc = (acc << 6) | v;
          if (++got === 4) { out[out.length] = (acc >> 16) & 255; out[out.length] = (acc >> 8) & 255; out[out.length] = acc & 255; acc = got = 0; }
        }
        if (got) {
          const whole = pads === 4 - got;
          if (pads && !whole && last !== 'stop-before-partial') bad('too little padding');
          if (whole || last !== 'stop-before-partial') {
            if (got === 1) bad('too short');
            if (!whole && last === 'strict') bad('no padding');
            if (last === 'strict' && (acc & (got === 2 ? 15 : 3))) bad('bits left over');
            out[out.length] = got === 2 ? (acc >> 4) & 255 : (acc >> 10) & 255;
            if (got === 3) out[out.length] = (acc >> 2) & 255;
          }
        }
        return new Uint8Array(out);
      },
    });
  }

  // Not the language's, but every engine's: an object's `stack`, as an error made now has.
  if (!Error.captureStackTrace) add(Error, {
    captureStackTrace(target) {
      if (!isObj(target)) throw new TypeError('not an object');
      const made = new Error();
      let head = '';
      try { head = String(target); } catch (e) { }
      const s = String(made.stack || ''), at = s.indexOf('\n');
      defineProperty(target, 'stack', { value: head + (at < 0 ? '' : s.slice(at)), writable: true, enumerable: false, configurable: true });
    },
  });
})(globalThis);
)JS";

}  // namespace fbx::xweb::js
