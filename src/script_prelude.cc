// What a page's script world gets that's simplest written in JavaScript itself: URL
// and URLSearchParams (the WHATWG URL Standard's API, over an RFC 3986 parse with the
// special schemes' rules: lower-case scheme and host, default ports dropped, "/" for an
// empty path, dot segments resolved); AbortController and AbortSignal; NodeFilter,
// TreeWalker and NodeIterator over the tree's own links.

namespace fbx::xweb {

extern const char* const kScriptPrelude;

const char* const kScriptPrelude = R"JS(
(function (global) {
  'use strict';
  // What a relative URL is from: the document's base, or in a worker (no document) its
  // own address.
  const baseURL = () => (typeof document === 'object' && document ? document.baseURI : location.href);
  const special = { 'http:': '80', 'https:': '443', 'ws:': '80', 'wss:': '443', 'ftp:': '21', 'file:': '' };
  const state = Symbol('url');
  const params = Symbol('params');
  const owner = Symbol('owner');
  const re = /^(?:([A-Za-z][A-Za-z0-9+.\-]*):)?(?:\/\/([^\/?#]*))?([^?#]*)(?:\?([^#]*))?(?:#(.*))?$/;

  function removeDots(path) {
    const out = [];
    const segs = path.split('/');
    for (let i = 0; i < segs.length; i++) {
      const s = segs[i];
      if (s === '..' || s.toLowerCase() === '%2e%2e') { if (out.length > 1) out.pop(); if (i === segs.length - 1) out.push(''); }
      else if (s === '.' || s.toLowerCase() === '%2e') { if (i === segs.length - 1) out.push(''); }
      else out.push(s);
    }
    let r = out.join('/');
    if (path.charAt(0) === '/' && r.charAt(0) !== '/') r = '/' + r;
    return r;
  }

  // What must be percent-encoded: by a regular expression, not a character at a time in
  // script (theverge.com made 10000 URLs: a second).
  const kNeedsEncoding = /[^\x21-\x7e]|["<>`{}]/u;
  const kEncodeEach = /[^\x21-\x7e]|["<>`{}]/gu;
  function encodePart(s, keep) {
    if (!kNeedsEncoding.test(s)) return s;
    return s.replace(kEncodeEach, (ch) => (ch.length === 1 && ch > ' ' && ch <= '~' && keep.indexOf(ch) >= 0 ? ch : encodeURIComponent(ch)));
  }

  // A host's non-ASCII labels as the DNS has them: Punycode (RFC 3492), "xn--…"
  // (core-js checks new URL('https://тест').host, and puts in its own URL if not).
  function punycodeLabel(label) {
    const cps = Array.from(label, (c) => c.codePointAt(0));
    if (cps.every((c) => c < 0x80)) return label;
    const base = 36, tMin = 1, tMax = 26, skew = 38, damp = 700;
    const digit = (d) => String.fromCharCode(d < 26 ? d + 97 : d + 22);
    const adapt = (delta, n, first) => {
      delta = first ? Math.floor(delta / damp) : delta >> 1;
      delta += Math.floor(delta / n);
      let k = 0;
      for (; delta > ((base - tMin) * tMax) >> 1; k += base) delta = Math.floor(delta / (base - tMin));
      return k + Math.floor(((base - tMin + 1) * delta) / (delta + skew));
    };
    let out = cps.filter((c) => c < 0x80).map((c) => String.fromCharCode(c)).join('');
    const b = out.length;
    let h = b;
    if (b > 0) out += '-';
    let n = 0x80, delta = 0, bias = 72;
    while (h < cps.length) {
      let m = Infinity;
      for (const c of cps) if (c >= n && c < m) m = c;
      delta += (m - n) * (h + 1);
      n = m;
      for (const c of cps) {
        if (c < n) ++delta;
        if (c === n) {
          let q = delta;
          for (let k = base; ; k += base) {
            const t = k <= bias ? tMin : k >= bias + tMax ? tMax : k - bias;
            if (q < t) break;
            out += digit(t + ((q - t) % (base - t)));
            q = Math.floor((q - t) / (base - t));
          }
          out += digit(q);
          bias = adapt(delta, h + 1, h === b);
          delta = 0;
          ++h;
        }
      }
      ++delta;
      ++n;
    }
    return 'xn--' + out;
  }
  function asciiHost(host) {
    if (!/[^\x00-\x7f]/.test(host) || host.startsWith('[')) return host;
    return host.normalize('NFC').split(/[.\u3002\uff0e\uff61]/).map(punycodeLabel).join('.');
  }

  function splitAuthority(auth, rec) {
    let host = auth;
    const at = host.lastIndexOf('@');
    rec.username = ''; rec.password = '';
    if (at >= 0) {
      const cred = host.slice(0, at);
      host = host.slice(at + 1);
      const colon = cred.indexOf(':');
      rec.username = colon >= 0 ? cred.slice(0, colon) : cred;
      rec.password = colon >= 0 ? cred.slice(colon + 1) : '';
    }
    let port = '';
    const m = /^(\[[^\]]*\]|[^:]*)(?::(\d*))?$/.exec(host);
    if (!m) throw new TypeError('Invalid URL');
    host = asciiHost(m[1].toLowerCase());
    port = m[2] || '';
    if (/[\s<>^|]/.test(host)) throw new TypeError('Invalid URL');
    if (port !== '') { port = String(parseInt(port, 10)); if (+port > 65535) throw new TypeError('Invalid URL'); }
    if (special[rec.protocol] === port) port = '';
    rec.hostname = host;
    rec.port = port;
  }

  function parse(input, base) {
    input = String(input).replace(/^[\u0000- ]+|[\u0000- ]+$/g, '').replace(/[\t\n\r]/g, '');
    const m = re.exec(input);
    if (!m) return null;
    let [, scheme, auth, path, query, frag] = m;
    const rec = { protocol: '', username: '', password: '', hostname: '', port: '', pathname: '', search: '', hash: '', opaque: false };
    if (scheme !== undefined) {
      rec.protocol = scheme.toLowerCase() + ':';
      const isSpecial = rec.protocol in special;
      if (isSpecial) path = path.replace(/\\/g, '/');
      if (auth === undefined && isSpecial && rec.protocol !== 'file:') {
        // "http:foo" — relative to a base of the same scheme, else its own authority.
        if (base && base.protocol === rec.protocol) return parse(input.slice(scheme.length + 1), base);
        const mm = /^\/*([^\/?#]*)(.*)$/.exec(path);
        auth = mm[1]; path = mm[2];
      }
      if (auth !== undefined) {
        splitAuthority(auth, rec);
        if (isSpecial && rec.protocol !== 'file:' && rec.hostname === '') return null;
        rec.pathname = removeDots(path || (isSpecial ? '/' : ''));
        if (isSpecial && rec.pathname === '') rec.pathname = '/';
      } else if (isSpecial) {
        rec.pathname = removeDots(path || '/');
      } else {
        rec.pathname = path;
        rec.opaque = path.charAt(0) !== '/';
      }
    } else {
      if (!base) return null;
      if (base.opaque && !(path === '' && query === undefined)) return null;
      rec.protocol = base.protocol;
      const isSpecial = rec.protocol in special;
      if (isSpecial) path = path.replace(/\\/g, '/');
      if (auth !== undefined) {
        splitAuthority(auth, rec);
        rec.pathname = removeDots(path || '/');
      } else {
        rec.username = base.username; rec.password = base.password; rec.hostname = base.hostname; rec.port = base.port;
        if (path === '') {
          rec.pathname = base.pathname;
          rec.opaque = base.opaque;
          if (query === undefined) query = base.search ? base.search.slice(1) : undefined;
        } else if (path.charAt(0) === '/') {
          rec.pathname = removeDots(path);
        } else {
          const dir = base.pathname.slice(0, base.pathname.lastIndexOf('/') + 1);
          rec.pathname = removeDots((dir || '/') + path);
        }
      }
    }
    if (!rec.opaque) rec.pathname = encodePart(rec.pathname, '');
    rec.search = query ? '?' + encodePart(query, '') : '';
    rec.hash = frag ? '#' + encodePart(frag, '') : '';
    return rec;
  }

  function hostOf(r) { return r.hostname + (r.port ? ':' + r.port : ''); }
  function hrefOf(r) {
    let s = r.protocol;
    if (r.hostname !== '' || r.protocol === 'file:' || (r.protocol in special)) {
      s += '//';
      if (r.username || r.password) s += r.username + (r.password ? ':' + r.password : '') + '@';
      s += hostOf(r);
    }
    return s + r.pathname + r.search + r.hash;
  }

  class URLSearchParams {
    constructor(init) {
      this[params] = [];
      this[owner] = null;
      if (init === undefined || init === null) return;
      if (typeof init === 'object' || typeof init === 'function') {
        if (typeof init[Symbol.iterator] === 'function') {
          for (const pair of init) {
            const p = Array.from(pair);
            if (p.length !== 2) throw new TypeError('each pair needs a name and a value');
            this[params].push([String(p[0]), String(p[1])]);
          }
        } else {
          for (const k of Object.keys(init)) this[params].push([k, String(init[k])]);
        }
      } else {
        this._parse(String(init));
      }
    }
    _parse(s) {
      this[params] = [];
      if (s.charAt(0) === '?') s = s.slice(1);
      for (const part of s.split('&')) {
        if (!part) continue;
        const eq = part.indexOf('=');
        const dec = x => { try { return decodeURIComponent(x.replace(/\+/g, ' ')); } catch (e) { return x; } };
        this[params].push(eq >= 0 ? [dec(part.slice(0, eq)), dec(part.slice(eq + 1))] : [dec(part), '']);
      }
    }
    _update() { if (this[owner]) { const s = this.toString(); this[owner][state].search = s ? '?' + s : ''; } }
    get size() { return this[params].length; }
    append(k, v) { this[params].push([String(k), String(v)]); this._update(); }
    delete(k, v) { k = String(k); this[params] = this[params].filter(p => !(p[0] === k && (v === undefined || p[1] === String(v)))); this._update(); }
    get(k) { k = String(k); const p = this[params].find(p => p[0] === k); return p ? p[1] : null; }
    getAll(k) { k = String(k); return this[params].filter(p => p[0] === k).map(p => p[1]); }
    has(k, v) { k = String(k); return this[params].some(p => p[0] === k && (v === undefined || p[1] === String(v))); }
    set(k, v) {
      k = String(k); v = String(v);
      const i = this[params].findIndex(p => p[0] === k);
      if (i < 0) this[params].push([k, v]);
      else { this[params][i][1] = v; this[params] = this[params].filter((p, j) => j <= i || p[0] !== k); }
      this._update();
    }
    sort() { this[params] = this[params].map((p, i) => [p, i]).sort((a, b) => a[0][0] < b[0][0] ? -1 : a[0][0] > b[0][0] ? 1 : a[1] - b[1]).map(x => x[0]); this._update(); }
    forEach(fn, thisArg) {
      // The live list: one the callback deletes from goes on from where it is now.
      for (let i = 0; i < this[params].length; ++i) { const [k, v] = this[params][i]; fn.call(thisArg, v, k, this); }
    }
    keys() { return this[params].map(p => p[0])[Symbol.iterator](); }
    values() { return this[params].map(p => p[1])[Symbol.iterator](); }
    entries() { return this[params].map(p => [p[0], p[1]])[Symbol.iterator](); }
    [Symbol.iterator]() { return this.entries(); }
    toString() {
      const enc = s => encodeURIComponent(s).replace(/%20/g, '+').replace(/[!'()~]/g, c => '%' + c.charCodeAt(0).toString(16).toUpperCase());
      return this[params].map(p => enc(p[0]) + '=' + enc(p[1])).join('&');
    }
    get [Symbol.toStringTag]() { return 'URLSearchParams'; }
  }

  class URL {
    constructor(url, base) {
      let b = null;
      if (base !== undefined) {
        b = base instanceof URL ? base[state] : parse(String(base), null);
        if (!b) throw new TypeError('Invalid base URL: ' + base);
      }
      const r = parse(url instanceof URL ? url.href : String(url), b);
      if (!r) throw new TypeError('Invalid URL: ' + url);
      this[state] = r;
      this[params] = null;
    }
    static canParse(url, base) { try { new URL(url, base); return true; } catch (e) { return false; } }
    static parse(url, base) { try { return new URL(url, base); } catch (e) { return null; } }
    get href() { return hrefOf(this[state]); }
    set href(v) { const r = parse(String(v), null); if (!r) throw new TypeError('Invalid URL: ' + v); this[state] = r; if (this[params]) this[params]._parse(r.search); }
    // (A blob: URL's is the one it was made in, whose URL it carries: a worker made of one
    // has its maker's origin, which MapLibre's worker checks every message against.)
    get origin() {
      const r = this[state];
      if (r.protocol === 'blob:') {
        const inner = parse(r.pathname, null);
        return inner && (inner.protocol === 'http:' || inner.protocol === 'https:') ? inner.protocol + '//' + hostOf(inner) : 'null';
      }
      return (r.protocol in special) && r.protocol !== 'file:' ? r.protocol + '//' + hostOf(r) : 'null';
    }
    get protocol() { return this[state].protocol; }
    set protocol(v) { v = String(v).replace(/:.*$/, '').toLowerCase(); if (/^[a-z][a-z0-9+.\-]*$/.test(v)) this[state].protocol = v + ':'; }
    get username() { return this[state].username; }
    set username(v) { this[state].username = encodePart(String(v), ''); }
    get password() { return this[state].password; }
    set password(v) { this[state].password = encodePart(String(v), ''); }
    get host() { return hostOf(this[state]); }
    set host(v) { const r = this[state]; try { splitAuthority(String(v), r); } catch (e) {} }
    get hostname() { return this[state].hostname; }
    set hostname(v) { this[state].hostname = String(v).toLowerCase(); }
    get port() { return this[state].port; }
    set port(v) { v = String(v); const r = this[state]; if (v === '') r.port = ''; else if (/^\d+/.test(v)) { const p = String(parseInt(v, 10)); r.port = special[r.protocol] === p ? '' : p; } }
    get pathname() { return this[state].pathname; }
    set pathname(v) { const r = this[state]; if (r.opaque) return; v = String(v); r.pathname = encodePart(removeDots(v.charAt(0) === '/' ? v : '/' + v), ''); }
    get search() { const s = this[state].search; return s === '?' ? '' : s; }
    set search(v) { v = String(v); if (v.charAt(0) === '?') v = v.slice(1); this[state].search = v ? '?' + encodePart(v, '') : ''; if (this[params]) this[params]._parse(v); }
    get searchParams() {
      if (!this[params]) { this[params] = new URLSearchParams(this[state].search); this[params][owner] = this; }
      return this[params];
    }
    get hash() { const h = this[state].hash; return h === '#' ? '' : h; }
    set hash(v) { v = String(v); if (v.charAt(0) === '#') v = v.slice(1); this[state].hash = v ? '#' + encodePart(v, '') : ''; }
    toString() { return this.href; }
    toJSON() { return this.href; }
    get [Symbol.toStringTag]() { return 'URL'; }
  }

  // DOMException, with its legacy codes.
  const exceptionCodes = { IndexSizeError: 1, HierarchyRequestError: 3, WrongDocumentError: 4, InvalidCharacterError: 5,
    NoModificationAllowedError: 7, NotFoundError: 8, NotSupportedError: 9, InvalidStateError: 11, SyntaxError: 12,
    InvalidModificationError: 13, NamespaceError: 14, InvalidAccessError: 15, TypeMismatchError: 17, SecurityError: 18,
    NetworkError: 19, AbortError: 20, URLMismatchError: 21, QuotaExceededError: 22, TimeoutError: 23,
    InvalidNodeTypeError: 24, DataCloneError: 25 };
  class DOMException extends Error {
    constructor(message = '', name = 'Error') {
      super(String(message));
      Object.defineProperty(this, 'name', { value: String(name), writable: true, configurable: true });
      Object.defineProperty(this, 'code', { value: exceptionCodes[name] || 0, configurable: true });
    }
    get [Symbol.toStringTag]() { return 'DOMException'; }
  }
  for (const [name, code] of Object.entries(exceptionCodes)) {
    const constant = name.replace(/([a-z])([A-Z])/g, '$1_$2').toUpperCase().replace(/_ERROR$/, '_ERR');
    DOMException[constant] = code; DOMException.prototype[constant] = code;
  }

  // AbortController and AbortSignal.
  const signalState = Symbol('signal');
  function domException(message, name) { return new DOMException(message, name); }
  class AbortSignal extends EventTarget {
    constructor(key) {
      if (key !== signalState) throw new TypeError('Illegal constructor');
      super();
      this[signalState] = { aborted: false, reason: undefined };
      this.onabort = null;
    }
    get aborted() { return this[signalState].aborted; }
    get reason() { return this[signalState].reason; }
    throwIfAborted() { if (this.aborted) throw this.reason; }
    _abort(reason) {
      const st = this[signalState];
      if (st.aborted) return;
      st.aborted = true;
      st.reason = reason === undefined ? domException('signal is aborted without reason', 'AbortError') : reason;
      this.dispatchEvent(new Event('abort'));   // (its onabort too)
    }
    static abort(reason) { const s = new AbortSignal(signalState); s._abort(reason); return s; }
    static timeout(ms) {
      const s = new AbortSignal(signalState);
      setTimeout(() => s._abort(domException('signal timed out', 'TimeoutError')), ms);
      return s;
    }
    static any(signals) {
      const s = new AbortSignal(signalState);
      for (const o of signals) {
        if (o.aborted) { s._abort(o.reason); return s; }
        o.addEventListener('abort', () => s._abort(o.reason));
      }
      return s;
    }
    get [Symbol.toStringTag]() { return 'AbortSignal'; }
  }
  class AbortController {
    constructor() { this._signal = new AbortSignal(signalState); }
    get signal() { return this._signal; }
    abort(reason) { this._signal._abort(reason); }
    get [Symbol.toStringTag]() { return 'AbortController'; }
  }

  // NodeFilter, TreeWalker and NodeIterator, over the tree's own links.
  const NodeFilter = {
    FILTER_ACCEPT: 1, FILTER_REJECT: 2, FILTER_SKIP: 3,
    SHOW_ALL: 0xFFFFFFFF, SHOW_ELEMENT: 0x1, SHOW_ATTRIBUTE: 0x2, SHOW_TEXT: 0x4, SHOW_CDATA_SECTION: 0x8,
    SHOW_PROCESSING_INSTRUCTION: 0x40, SHOW_COMMENT: 0x80, SHOW_DOCUMENT: 0x100, SHOW_DOCUMENT_TYPE: 0x200,
    SHOW_DOCUMENT_FRAGMENT: 0x400,
  };
  function acceptNode(walker, node) {
    if (!((1 << (node.nodeType - 1)) & walker.whatToShow)) return NodeFilter.FILTER_SKIP;
    const f = walker.filter;
    if (!f) return NodeFilter.FILTER_ACCEPT;
    return typeof f === 'function' ? f(node) : f.acceptNode(node);
  }
  class TreeWalker {
    constructor(root, whatToShow, filter) {
      this.root = root; this.whatToShow = whatToShow >>> 0; this.filter = filter || null; this.currentNode = root;
    }
    parentNode() {
      let n = this.currentNode;
      while (n && n !== this.root) {
        n = n.parentNode;
        if (n && acceptNode(this, n) === NodeFilter.FILTER_ACCEPT) return this.currentNode = n;
      }
      return null;
    }
    _child(first) {
      let n = first ? this.currentNode.firstChild : this.currentNode.lastChild;
      while (n) {
        const r = acceptNode(this, n);
        if (r === NodeFilter.FILTER_ACCEPT) return this.currentNode = n;
        if (r === NodeFilter.FILTER_SKIP) {
          const c = first ? n.firstChild : n.lastChild;
          if (c) { n = c; continue; }
        }
        while (n) {
          const sib = first ? n.nextSibling : n.previousSibling;
          if (sib) { n = sib; break; }
          const p = n.parentNode;
          if (!p || p === this.root || p === this.currentNode) return null;
          n = p;
        }
      }
      return null;
    }
    firstChild() { return this._child(true); }
    lastChild() { return this._child(false); }
    _sibling(next) {
      let n = this.currentNode;
      if (n === this.root) return null;
      while (true) {
        let sib = next ? n.nextSibling : n.previousSibling;
        while (sib) {
          n = sib;
          const r = acceptNode(this, n);
          if (r === NodeFilter.FILTER_ACCEPT) return this.currentNode = n;
          sib = next ? n.firstChild : n.lastChild;
          if (r === NodeFilter.FILTER_REJECT || !sib) sib = next ? n.nextSibling : n.previousSibling;
        }
        n = n.parentNode;
        if (!n || n === this.root) return null;
        if (acceptNode(this, n) === NodeFilter.FILTER_ACCEPT) return null;
      }
    }
    nextSibling() { return this._sibling(true); }
    previousSibling() { return this._sibling(false); }
    nextNode() {
      let n = this.currentNode;
      let r = NodeFilter.FILTER_ACCEPT;
      while (true) {
        while (r !== NodeFilter.FILTER_REJECT && n.firstChild) {
          n = n.firstChild;
          r = acceptNode(this, n);
          if (r === NodeFilter.FILTER_ACCEPT) return this.currentNode = n;
        }
        let sib = null;
        let t = n;
        while (t) {
          if (t === this.root) return null;
          sib = t.nextSibling;
          if (sib) break;
          t = t.parentNode;
        }
        if (!sib) return null;
        n = sib;
        r = acceptNode(this, n);
        if (r === NodeFilter.FILTER_ACCEPT) return this.currentNode = n;
      }
    }
    previousNode() {
      let n = this.currentNode;
      while (n !== this.root) {
        let sib = n.previousSibling;
        while (sib) {
          n = sib;
          let r = acceptNode(this, n);
          while (r !== NodeFilter.FILTER_REJECT && n.lastChild) {
            n = n.lastChild;
            r = acceptNode(this, n);
          }
          if (r === NodeFilter.FILTER_ACCEPT) return this.currentNode = n;
          sib = n.previousSibling;
        }
        if (n === this.root || !n.parentNode) return null;
        n = n.parentNode;
        if (acceptNode(this, n) === NodeFilter.FILTER_ACCEPT) return this.currentNode = n;
      }
      return null;
    }
  }
  class NodeIterator {
    constructor(root, whatToShow, filter) {
      this._walker = new TreeWalker(root, whatToShow, filter);
      this.root = root; this.whatToShow = whatToShow >>> 0; this.filter = filter || null;
      this._started = false;
    }
    get referenceNode() { return this._walker.currentNode; }
    nextNode() {
      if (!this._started) {
        this._started = true;
        if (acceptNode(this._walker, this.root) === NodeFilter.FILTER_ACCEPT) return this.root;
      }
      return this._walker.nextNode();
    }
    previousNode() { return this._walker.previousNode(); }
    detach() {}
  }
  if (global.document) {
    const docProto = Object.getPrototypeOf(global.document);
    docProto.createTreeWalker = function (root, whatToShow = 0xFFFFFFFF, filter = null) { return new TreeWalker(root, whatToShow, filter); };
    docProto.createNodeIterator = function (root, whatToShow = 0xFFFFFFFF, filter = null) { return new NodeIterator(root, whatToShow, filter); };
  }

  // Blob, FormData, Headers, Request, Response, fetch and XMLHttpRequest, over the
  // browser's __xwebFetch.
  const queueTask = global.__xwebTask || ((f) => setTimeout(f, 0));
  delete global.__xwebTask;
  const whenIdle = global.__xwebIdle || ((f) => setTimeout(() => f(false, 50), 1)), notIdle = global.__xwebIdleCancel || clearTimeout;
  delete global.__xwebIdle; delete global.__xwebIdleCancel;
  const textRects = global.__xwebTextRects || (() => []);   // (a text node's boxes: Range)
  delete global.__xwebTextRects;
  // What's selected of the page's text, and to select it (both the Selection's).
  const pageSelection = global.__xwebPageSelection || (() => undefined), selectPage = global.__xwebSelectPage || (() => {});
  delete global.__xwebPageSelection;
  delete global.__xwebSelectPage;
  const copyOut = global.__xwebCopy || (() => false);     // (to the clipboard: only just after a click or a key)
  delete global.__xwebCopy;
  let picked = null;                                   // the field a script selected in last
  // Two places in the tree, (node, offset) each: -1, 0 or 1 as the first is before the second.
  const comparePlaces = (a, ao, b, bo) => {
    if (a === b) return Math.sign(ao - bo);
    const under = (top, n) => { while (n.parentNode !== top) n = n.parentNode; return Array.prototype.indexOf.call(top.childNodes, n); };
    const where = a.compareDocumentPosition(b);
    if (where & 16) return under(a, b) < ao ? 1 : -1;    // (b is in a)
    if (where & 8) return under(b, a) < bo ? -1 : 1;
    return where & 4 ? -1 : 1;
  };
  const lengthOf = (n) => (n.nodeType === 1 || n.nodeType === 9 || n.nodeType === 11 ? n.childNodes.length : (n.data ?? '').length);
  // The text in a Range: each text node of it, with from where to where.
  const rangeTexts = (r) => {
    const sc = r.startContainer, so = r.startOffset, ec = r.endContainer, eo = r.endOffset, out = [];
    const one = (t) => {
      const from = t === sc ? so : 0, to = t === ec ? eo : t.data.length;
      if (from < to && (t === sc || comparePlaces(t, 0, sc, so) >= 0) && (t === ec || comparePlaces(t, to, ec, eo) <= 0)) out.push([t, from, to]);
    };
    const root = r.commonAncestorContainer;
    if (root.nodeType === 3) return one(root), out;
    const walker = document.createTreeWalker(root, 4);
    if (sc.nodeType === 3) walker.currentNode = sc, one(sc);
    for (let t; (t = walker.nextNode());) {
      if (comparePlaces(t, 0, ec, eo) >= 0) break;
      one(t);
    }
    return out;
  };
  const native = global.__xwebFetch;
  delete global.__xwebFetch;
  const bytes = Symbol('bytes');
  function toBytes(part) {
    if (part instanceof Blob) return part[bytes];
    if (part instanceof ArrayBuffer) return new Uint8Array(part.slice(0));
    if (ArrayBuffer.isView(part)) return new Uint8Array(part.buffer.slice(part.byteOffset, part.byteOffset + part.byteLength));
    return new TextEncoder().encode(String(part));
  }
  class Blob {
    constructor(parts = [], options = {}) {
      const chunks = Array.from(parts, toBytes);
      const out = new Uint8Array(chunks.reduce((n, c) => n + c.length, 0));
      let at = 0;
      for (const c of chunks) { out.set(c, at); at += c.length; }
      this[bytes] = out;
      this._type = options.type ? String(options.type).toLowerCase() : '';
    }
    get size() { return this[bytes].length; }
    slice(start, end, type) { const b = new Blob([], { type }); b[bytes] = this[bytes].slice(start, end); return b; }
    text() { return Promise.resolve(new TextDecoder().decode(this[bytes])); }
    stream() {
      const b = this[bytes];
      let at = 0;
      return new ReadableStream({ pull(c) {
        if (at < b.length) c.enqueue(b.slice(at, at += 65536));
        if (at >= b.length) c.close();
      } });
    }
    arrayBuffer() { return Promise.resolve(this[bytes].slice().buffer); }
    bytes() { return Promise.resolve(this[bytes].slice()); }
    get [Symbol.toStringTag]() { return 'Blob'; }
  }
  class File extends Blob {
    constructor(parts, name, options = {}) { super(parts, options); this._name = String(name); this._lastModified = options.lastModified ?? Date.now(); }
    get [Symbol.toStringTag]() { return 'File'; }
  }
  // blob: URLs for Blobs, which fetch() answers from here until they're revoked.
  const blobUrls = new Map();
  URL.createObjectURL = function createObjectURL(obj) {
    if (!(obj instanceof Blob)) throw new TypeError("createObjectURL takes a Blob");
    let id = '';
    for (let i = 0; i < 32; i++) id += '0123456789abcdef'[Math.floor(Math.random() * 16)];
    const url = 'blob:' + (typeof location === 'object' && location.origin ? location.origin : 'null') + '/' +
      id.slice(0, 8) + '-' + id.slice(8, 12) + '-' + id.slice(12, 16) + '-' + id.slice(16, 20) + '-' + id.slice(20);
    if (blobUrls.size < 10000) blobUrls.set(url, obj);
    return url;
  };
  URL.revokeObjectURL = function revokeObjectURL(url) { blobUrls.delete(String(url)); };
  const controlValues = new WeakMap();   // a custom element's own value, for its form (ElementInternals.setFormValue)
  let anyControlValue = false;
  class FormData {
    constructor(form, submitter, before) {
      this._entries = [];
      if (form && form.elements) {
        let els = Array.from(form.elements);
        if (anyControlValue) {
          const own = Array.from(form.getRootNode().querySelectorAll('*')).filter(e => controlValues.has(e) && controlValues.get(e).form === form);
          els = els.concat(own.filter(e => !els.includes(e)));
        }
        if (submitter && !els.includes(submitter)) els.push(submitter);   // (a picture isn't among a form's elements)
        if (els.length > form.elements.length) els.sort((a, b) => a === b ? 0 : a.compareDocumentPosition(b) & 4 ? -1 : 1);
        for (const el of els) {
          const own = controlValues.get(el);
          if (own) {
            const v = own.value;
            if (v === null || v === undefined || el.hasAttribute('disabled')) continue;
            if (v instanceof FormData) this._entries.push(...v._entries.map(e => e.slice()));
            else if (el.getAttribute('name')) this._entries.push([el.getAttribute('name'), FormData.#value(v)]);
            continue;
          }
          if (el === submitter && (el.type || '').toLowerCase() === 'image' && !el.matches(':disabled')) {
            const at = el.name ? el.name + '.' : '';
            this._entries.push([at + 'x', '0'], [at + 'y', '0']);
            continue;
          }
          if (!el.name || el.matches(':disabled')) continue;
          const type = (el.type || '').toLowerCase();
          if (el === submitter) { this._entries.push([el.name, String(el.value ?? '')]); continue; }
          if ((type === 'checkbox' || type === 'radio') && !el.checked) continue;
          if (type === 'submit' || type === 'button' || type === 'reset' || type === 'image') continue;
          if (type === 'file') {                            // (none chosen: one with no name)
            const chosen = Array.from(el.files || []);
            for (const f of chosen.length ? chosen : [new File([], '', { type: 'application/octet-stream' })]) this._entries.push([el.name, f]);
            continue;
          }
          if (['fieldset', 'output', 'object'].includes(el.localName)) continue;
          if (type === 'select-one' && (el.selectedIndex < 0 || el.options[el.selectedIndex]?.disabled)) continue;
          if (type === 'select-multiple') { for (const o of el.selectedOptions) if (!o.disabled) this._entries.push([el.name, String(o.value)]); continue; }
          this._entries.push([el.name, String(el.value ?? '')]);
        }
        if (before === asWas) this[asWas] = this._entries.slice();
        if (form.nodeType) {                                // (it may put in more, or take some out)
          const e = new Event('formdata', { bubbles: true });
          Object.setPrototypeOf(e, FormDataEvent.prototype);
          Object.defineProperty(e, 'formData', { value: this, enumerable: true, configurable: true });
          form.dispatchEvent(e);
        }
      }
    }
    append(k, v, name) { this._entries.push([String(k), FormData.#value(v, name)]); }
    // What's kept: text, or a file under the name given (a Blob has none of its own).
    static #value(v, name) {
      if (!(v instanceof Blob)) return String(v);
      if (v instanceof File && name === undefined) return v;
      const f = new File([], name === undefined ? 'blob' : name, { type: v.type, lastModified: v instanceof File ? v.lastModified : undefined });
      f[bytes] = v[bytes];
      return f;
    }
    delete(k) { k = String(k); this._entries = this._entries.filter(e => e[0] !== k); }
    get(k) { k = String(k); const e = this._entries.find(e => e[0] === k); return e ? e[1] : null; }
    getAll(k) { k = String(k); return this._entries.filter(e => e[0] === k).map(e => e[1]); }
    has(k) { k = String(k); return this._entries.some(e => e[0] === k); }
    set(k, v, name) {
      k = String(k);
      const at = this._entries.findIndex(e => e[0] === k), entry = [k, FormData.#value(v, name)];
      if (at < 0) { this._entries.push(entry); return; }
      this._entries = this._entries.filter((e, i) => e[0] !== k || i === at);
      this._entries[at] = entry;
    }
    forEach(fn, thisArg) { for (const [k, v] of this._entries) fn.call(thisArg, v, k, this); }
    keys() { return this._entries.map(e => e[0])[Symbol.iterator](); }
    values() { return this._entries.map(e => e[1])[Symbol.iterator](); }
    entries() { return this._entries.map(e => [e[0], e[1]])[Symbol.iterator](); }
    [Symbol.iterator]() { return this.entries(); }
    get [Symbol.toStringTag]() { return 'FormData'; }
  }
  // Asked when a form is sent: what with, if that isn't just what's in its fields.
  const asWas = Symbol('as was');
  if (typeof HTMLFormElement === 'function')
    Object.defineProperty(HTMLFormElement.prototype, '[[told entries]]', { value(submitter) {
      const data = new FormData(this, submitter, asWas), was = data[asWas], now = data._entries;
      const own = anyControlValue && Array.from(this.getRootNode().querySelectorAll('*')).some(e => controlValues.has(e) && controlValues.get(e).form === this);
      if (!own && was.length === now.length && was.every((e, i) => e === now[i])) return null;
      return now.map(([k, v]) => v instanceof File ? [k, v.name, v.type, v.lastModified, v[bytes]] : [k, String(v)]);
    } });
  class Headers {
    constructor(init) {
      this._list = [];
      if (init instanceof Headers) init.forEach((v, k) => this.append(k, v));
      else if (init && typeof init[Symbol.iterator] === 'function') for (const [k, v] of init) this.append(k, v);
      else if (init && typeof init === 'object') for (const k of Object.keys(init)) this.append(k, init[k]);
    }
    append(k, v) { this._list.push([String(k).toLowerCase(), String(v).trim()]); }
    delete(k) { k = String(k).toLowerCase(); this._list = this._list.filter(e => e[0] !== k); }
    get(k) { k = String(k).toLowerCase(); const v = this._list.filter(e => e[0] === k).map(e => e[1]); return v.length ? v.join(', ') : null; }
    has(k) { k = String(k).toLowerCase(); return this._list.some(e => e[0] === k); }
    set(k, v) { this.delete(k); this.append(k, v); }
    getSetCookie() { return []; }
    _sorted() {
      const names = [...new Set(this._list.map(e => e[0]))].sort();
      return names.map(n => [n, this.get(n)]);
    }
    forEach(fn, thisArg) { for (const [k, v] of this._sorted()) fn.call(thisArg, v, k, this); }
    keys() { return this._sorted().map(e => e[0])[Symbol.iterator](); }
    values() { return this._sorted().map(e => e[1])[Symbol.iterator](); }
    entries() { return this._sorted()[Symbol.iterator](); }
    [Symbol.iterator]() { return this.entries(); }
    get [Symbol.toStringTag]() { return 'Headers'; }
  }
  // A body and the content type it implies.
  function extractBody(body) {
    if (body === undefined || body === null) return [null, null];
    if (typeof body === 'string') return [body, 'text/plain;charset=UTF-8'];
    if (body instanceof URLSearchParams) return [body.toString(), 'application/x-www-form-urlencoded;charset=UTF-8'];
    if (body instanceof Blob) return [body[bytes].slice().buffer, body.type || null];
    if (body instanceof ArrayBuffer || ArrayBuffer.isView(body)) return [body, null];
    if (body instanceof FormData) {
      const boundary = '----xweb' + Math.random().toString(16).slice(2) + Date.now().toString(16);
      // In parts, not as one text: a picture's bytes aren't characters.
      const parts = [], lines = v => String(v).replace(/\r\n|\r|\n/g, '\r\n');
      const quoted = v => v.replace(/\n/g, '%0A').replace(/\r/g, '%0D').replace(/"/g, '%22');
      for (const [k, v] of body._entries) {
        const head = '--' + boundary + '\r\nContent-Disposition: form-data; name="' + quoted(lines(k)) + '"';
        if (v instanceof Blob) parts.push(head + '; filename="' + quoted(v.name) + '"\r\nContent-Type: ' + (v.type || 'application/octet-stream') + '\r\n\r\n', v, '\r\n');
        else parts.push(head + '\r\n\r\n' + lines(v) + '\r\n');
      }
      parts.push('--' + boundary + '--\r\n');
      return [new Blob(parts)[bytes].buffer, 'multipart/form-data; boundary=' + boundary];
    }
    return [String(body), 'text/plain;charset=UTF-8'];
  }
  // The other way: a multipart/form-data body's bytes to a FormData.
  function partsOf(b, type) {
    const m = /;\s*boundary\s*=\s*(?:"([^"]*)"|([^;\s]*))/i.exec(type), bad = () => new TypeError('the body is no form');
    if (!m || !(m[1] || m[2])) throw bad();
    const mark = '--' + (m[1] || m[2]), f = new FormData(), text = new TextDecoder();
    const all = new TextDecoder('latin1').decode(b);      // (a character for each byte: only to find places in)
    let at = all.startsWith(mark) ? 0 : all.indexOf('\r\n' + mark) + 2;
    if (at === 1) throw bad();
    for (;;) {
      at += mark.length;
      if (all.startsWith('--', at)) return f;
      if (!all.startsWith('\r\n', at)) throw bad();
      const body = all.indexOf('\r\n\r\n', at), end = body < 0 ? -1 : all.indexOf('\r\n' + mark, body + 2);
      if (end < 0) throw bad();
      let name = null, file = null, kind = 'text/plain';
      for (const line of text.decode(b.subarray(at + 2, body)).split('\r\n')) {
        const colon = line.indexOf(':'), what = line.slice(0, colon).trim().toLowerCase(), value = line.slice(colon + 1).trim();
        if (what === 'content-type') kind = value;
        if (what !== 'content-disposition') continue;
        const said = k => { const q = new RegExp(';\\s*' + k + '="([^"]*)"', 'i').exec(value); return q && q[1].replace(/%0A/gi, '\n').replace(/%0D/gi, '\r').replace(/%22/g, '"'); };
        name = said('name'); file = said('filename');
      }
      if (name === null) throw bad();
      const is = b.slice(Math.min(body + 4, end), end);
      f.append(name, file === null ? text.decode(is) : new File([is], file, { type: kind }));
      at = end + 2;
    }
  }
  const bodyData = Symbol('body');
  class Body {
    get bodyUsed() { return this._used === true; }
    // The body as a stream (Next.js reads its responses with body.getReader()): all of it in
    // one chunk, the body used once it's read.
    get body() {
      if (this._stream) return this._stream;
      if (this[bodyData] === null || this[bodyData] === undefined) return null;
      {
        const self = this;
        this._stream = new ReadableStream({
          pull(c) {
            const data = self[bodyData] || new Uint8Array(0);
            self._used = true;
            if (data.length) c.enqueue(data.slice());
            c.close();
          },
        }, { highWaterMark: 0 });
      }
      return this._stream;
    }
    _take() {
      if (this._used) return Promise.reject(new TypeError('the body has already been read'));
      const own = this[bodyData] === undefined ? this._stream : null;   // (made of a stream: read to its end)
      if (own && own.locked) return Promise.reject(new TypeError('the body\'s stream is locked'));
      this._used = true;
      if (!own) return Promise.resolve(this[bodyData] || new Uint8Array(0));
      const reader = own.getReader(), parts = [];
      let length = 0;
      const step = () => reader.read().then(({ value, done }) => {
        if (!done) {
          if (!(value instanceof Uint8Array)) throw new TypeError('the body\'s stream gave something other than bytes');
          parts.push(value); length += value.length;
          return step();
        }
        const all = new Uint8Array(length);
        let at = 0;
        for (const part of parts) { all.set(part, at); at += part.length; }
        return all;
      });
      return step();
    }
    arrayBuffer() { return this._take().then(b => b.slice().buffer); }
    bytes() { return this._take().then(b => b.slice()); }
    text() { return this._take().then(b => new TextDecoder().decode(b)); }
    json() { return this.text().then(t => JSON.parse(t)); }
    blob() { return this._take().then(b => { const x = new Blob([], { type: this.headers.get('content-type') || '' }); x[bytes] = b.slice(); return x; }); }
    formData() {
      const type = this.headers.get('content-type') || '';
      return this._take().then(b => {
        if (/^\s*multipart\/form-data\s*(;|$)/i.test(type)) return partsOf(b, type);
        if (!/^\s*application\/x-www-form-urlencoded\s*(;|$)/i.test(type)) throw new TypeError('the body is no form');
        const f = new FormData();
        for (const [k, v] of new URLSearchParams(new TextDecoder().decode(b))) f.append(k, v);
        return f;
      });
    }
  }
  class Request extends Body {
    constructor(input, init = {}) {
      super();
      const from = input instanceof Request ? input : null;
      this._url = from ? from.url : new URL(String(input), baseURL()).href;
      this._method = String(init.method || (from && from.method) || 'GET').toUpperCase();
      this._headers = new Headers(init.headers || (from && from.headers) || undefined);
      this._signal = init.signal || (from && from.signal) || null;
      this._credentials = init.credentials || 'same-origin';
      this._mode = init.mode || 'cors';
      this._cache = init.cache || 'default';
      this._redirect = init.redirect || 'follow';
      this._referrer = 'about:client';
      const [b, type] = extractBody(init.body !== undefined ? init.body : from ? from._source : undefined);
      if (b !== null && (this.method === 'GET' || this.method === 'HEAD')) throw new TypeError('a GET or HEAD request can\'t have a body');
      this._source = b;
      if (type && !this.headers.has('content-type')) this.headers.set('content-type', type);
      this[bodyData] = b === null ? null : toBytes(b);
    }
    clone() { return new Request(this); }
    get destination() { return ''; } get referrerPolicy() { return ''; } get integrity() { return ''; } get keepalive() { return false; }
    get [Symbol.toStringTag]() { return 'Request'; }
  }
  const statusTexts = { 200: 'OK', 201: 'Created', 204: 'No Content', 301: 'Moved Permanently', 302: 'Found', 304: 'Not Modified',
                        400: 'Bad Request', 401: 'Unauthorized', 403: 'Forbidden', 404: 'Not Found', 500: 'Internal Server Error' };
  class Response extends Body {
    constructor(body = null, init = {}) {
      super();
      const status = init.status === undefined ? 200 : Number(init.status);
      if (status < 200 || status > 599) throw new RangeError('a status must be from 200 to 599');
      this._status = status;
      this._statusText = init.statusText !== undefined ? String(init.statusText) : '';
      this._headers = new Headers(init.headers);
      if (body instanceof global.ReadableStream) {   // (new Response(file.stream().pipeThrough(…)).arrayBuffer())
        if (body.locked) throw new TypeError('the stream is locked');
        this._stream = body;
        this[bodyData] = undefined;
      } else {
        const [b, type] = extractBody(body);
        if (type && !this.headers.has('content-type')) this.headers.set('content-type', type);
        this[bodyData] = b === null ? null : toBytes(b);
      }
      this._url = ''; this._redirected = false; this._type = 'default';
    }
    get ok() { return this._status >= 200 && this.status < 300; }
    clone() { if (this._used) throw new TypeError('the body has already been read'); const r = new Response(null, this); r[bodyData] = this[bodyData]; if (this[bodyData] === undefined) [this._stream, r._stream] = this._stream.tee(); r._url = this.url; r._type = this.type; r._redirected = this.redirected; return r; }
    static json(data, init = {}) { const h = new Headers(init.headers); if (!h.has('content-type')) h.set('content-type', 'application/json'); return new Response(JSON.stringify(data), { ...init, headers: h }); }
    static error() { const r = new Response(null, { status: 200 }); r._status = 0; r._type = 'error'; return r; }
    static redirect(url, status = 302) { return new Response(null, { status, headers: { location: new URL(url, baseURL()).href } }); }
    get [Symbol.toStringTag]() { return 'Response'; }
  }
  function abortError(signal) { return signal.reason !== undefined ? signal.reason : domException('The operation was aborted.', 'AbortError'); }
  // (A method, as built-in functions are, without a "prototype".)
  const { fetch } = { fetch(input, init) {
    let req;
    try { req = new Request(input, init); } catch (e) { return Promise.reject(e); }
    if (req.signal && req.signal.aborted) return Promise.reject(abortError(req.signal));
    if (req.url.startsWith('blob:')) {
      const blob = blobUrls.get(req.url.split('#')[0]);
      if (!blob || req.method !== 'GET') return Promise.reject(new TypeError('Failed to fetch'));
      const res = new Response(null, { status: 200, headers: blob.type ? { 'content-type': blob.type } : {} });
      res[bodyData] = blob[bytes].slice();
      res._url = req.url;
      return Promise.resolve(res);
    }
    // Its body as it arrives, where the browser can give it so (`streamed`): the stream is
    // fed from here, whether or not the page has asked for it yet.
    let control = null;
    const arriving = new ReadableStream({ start(c) { control = c; } });
    // (Gives back true once none of it's wanted any more: the browser stops the transfer.)
    const sink = (chunk, end, error) => {
      if (req.signal && req.signal.aborted) return true;
      try {
        if (chunk) control.enqueue(new Uint8Array(chunk));
        if (end && error) control.error(new TypeError('network error'));
        else if (end) control.close();
      } catch (e) { return true; }   // (closed already: cancelled)
      return false;
    };
    const done = native(req.url, req.method, [...req.headers], req._source, req.mode, req.credentials, false, sink).then(([status, url, type, buf, headers, kind, streamed]) => {
      if (req.signal && req.signal.aborted) throw abortError(req.signal);
      const res = new Response(null, { status: 200, headers });
      res._status = status;
      res._statusText = statusTexts[status] || '';
      if (streamed) {
        res[bodyData] = undefined;
        res._stream = arriving;
        if (req.signal) req.signal.addEventListener('abort', () => { try { control.error(abortError(req.signal)); } catch (e) {} });
      } else {
        res[bodyData] = new Uint8Array(buf);
      }
      res._url = url; res._redirected = kind !== 'opaque' && url !== req.url.split('#')[0]; res._type = kind;
      return res;
    });
    if (!req.signal) return done;
    return new Promise((resolve, reject) => {
      req.signal.addEventListener('abort', () => reject(abortError(req.signal)));
      done.then(resolve, reject);
    });
  } };
  // (Private: wrappers keep notes of their own on a request, _url and _method by name.)
  class XMLHttpRequest extends EventTarget {
    #aborted; #bytes; #credentials; #headers; #method; #override; #parsed; #readyState; #response; #responseHeaders; #responseType; #responseURL; #status; #statusText; #sync; #timeout; #type; #upload; #url;
    constructor() {
      super();
      this.#readyState = 0; this.#status = 0; this.#statusText = ''; this.#responseType = ''; this.#responseURL = '';
      this.#timeout = 0; this.#credentials = false; this.#upload = new EventTarget();
      this.#headers = new Headers(); this.#response = null; this.#type = '';
      for (const n of ['onreadystatechange', 'onload', 'onerror', 'onabort', 'onloadend', 'onloadstart', 'onprogress', 'ontimeout']) this[n] = null;
    }
    // (dispatchEvent calls the on<type> property too: calling it here as well ran
    // Angular's onload twice, the second time after it had let go of the request.)
    #fire(type) { this.dispatchEvent(new Event(type)); }
    // (On the prototype, as in a browser: github-buttons asks `"withCredentials" in
    // XMLHttpRequest.prototype` before it draws its buttons in a shadow root.)
    get withCredentials() { return this.#credentials; }
    set withCredentials(v) { this.#credentials = !!v; }
    get readyState() { return this.#readyState; }
    get status() { return this.#status; }
    get statusText() { return this.#statusText; }
    get responseURL() { return this.#responseURL; }
    get upload() { return this.#upload; }
    get timeout() { return this.#timeout; }
    set timeout(v) { this.#timeout = v >>> 0; }
    get responseType() { return this.#responseType; }
    set responseType(v) {
      v = String(v);
      if (['', 'arraybuffer', 'blob', 'document', 'json', 'text'].includes(v)) this.#responseType = v;
    }
    #state(n) { this.#readyState = n; this.#fire('readystatechange'); }
    open(method, url, async = true) {
      this.#method = String(method).toUpperCase(); this.#url = new URL(String(url), baseURL()).href;
      this.#headers = new Headers(); this.#aborted = false; this.#response = null; this.#status = 0;
      this.#sync = async === false;
      this.#state(1);
    }
    setRequestHeader(k, v) { if (this.readyState !== 1) throw new Error('InvalidStateError'); this.#headers.append(k, v); }
    getResponseHeader(k) { return this.#responseHeaders ? this.#responseHeaders.get(k) : null; }
    getAllResponseHeaders() { return this.#responseHeaders ? [...this.#responseHeaders].map(([k, v]) => k + ': ' + v + '\r\n').join('') : ''; }
    overrideMimeType(t) { this.#override = t; }
    send(body) {
      if (this.readyState !== 1) throw new Error('InvalidStateError');
      const [b, type] = extractBody(this.#method === 'GET' || this.#method === 'HEAD' ? null : body);
      this.#fire('loadstart');
      if (type && !this.#headers.has('content-type')) this.#headers.set('content-type', type);
      const done = ([status, url, ctype, buf, headers]) => {
        if (this.#aborted) return;
        this.#status = status; this.#statusText = statusTexts[status] || ''; this.#responseURL = url; this.#type = ctype;
        this.#responseHeaders = new Headers(headers);
        this.#bytes = new Uint8Array(buf); this.#parsed = undefined;
        this.#state(2); this.#state(3); this.#state(4);
        this.#fire('load'); this.#fire('loadend');
      };
      const failed = () => {
        if (this.#aborted) return;
        this.#state(4); this.#fire('error'); this.#fire('loadend');
      };
      const credentials = this.withCredentials ? 'include' : 'same-origin';
      if (this.#sync) {
        // Waited for, as old pages (jQuery's async: false) read the answer on the next line.
        let parts;
        try { parts = native(this.#url, this.#method, [...this.#headers], b, 'cors', credentials, true); } catch (e) { failed(); throw domException('Failed to execute \'send\' on \'XMLHttpRequest\'', 'NetworkError'); }
        if (!(parts instanceof Promise)) { done(parts); return; }
        parts.then(done, failed);   // (no waiting here: sent the usual way)
        return;
      }
      native(this.#url, this.#method, [...this.#headers], b, 'cors', credentials).then(done, failed);
    }
    abort() { this.#aborted = true; if (this.readyState > 0 && this.readyState < 4) { this.#state(4); this.#fire('abort'); this.#fire('loadend'); } this.#readyState = 0; }
    // Text in the charset the response (or overrideMimeType) names: Nate's EUC-KR keywords.
    #text() {
      const m = /charset\s*=\s*"?([^";\s]+)/i.exec(this.#override || this.#type || '');
      try { return new TextDecoder(m ? m[1] : 'utf-8').decode(this.#bytes); } catch (e) { return new TextDecoder().decode(this.#bytes); }
    }
    get responseText() {
      if (this.responseType !== '' && this.responseType !== 'text') throw new Error('InvalidStateError');
      return this.#bytes ? this.#text() : '';
    }
    get response() {
      if (!this.#bytes) return this.responseType === '' || this.responseType === 'text' ? '' : null;
      switch (this.responseType) {
        case 'json': try { return JSON.parse(new TextDecoder().decode(this.#bytes)); } catch (e) { return null; }
        case 'arraybuffer': return this.#bytes.slice().buffer;
        case 'blob': { const b = new Blob([], { type: this.#type }); b[bytes] = this.#bytes.slice(); return b; }
        case 'document': return this.#document();
        default: return this.#text();
      }
    }
    get responseXML() {
      if (this.responseType !== '' && this.responseType !== 'document') throw new DOMException('responseXML is only for documents', 'InvalidStateError');
      return this.#document();
    }
    // The response as a document, once it's all here: XML by its type (crystal-lang.org's
    // logo, an icosahedron's points as XML), HTML only when responseType asks for one.
    #document() {
      if (this.readyState !== 4 || !this.#bytes || typeof DOMParser !== 'function') return null;
      if (this.#parsed !== undefined) return this.#parsed;
      const type = String(this.#override || this.#type || '').split(';')[0].trim().toLowerCase();
      const xml = type === 'text/xml' || type === 'application/xml' || type.endsWith('+xml');
      const html = type === 'text/html' && this.responseType === 'document';
      let doc = null;
      if (xml || html || (type === '' && this.responseType === 'document')) {
        try { doc = new DOMParser().parseFromString(this.#text(), html ? 'text/html' : 'application/xml'); } catch (e) { doc = null; }
      }
      return this.#parsed = doc;
    }
  }
  for (const [k, v] of [['UNSENT', 0], ['OPENED', 1], ['HEADERS_RECEIVED', 2], ['LOADING', 3], ['DONE', 4]]) {
    XMLHttpRequest[k] = v; XMLHttpRequest.prototype[k] = v;
  }

  // What's read of them is on their prototypes, as in a browser (consent scripts take the
  // getters from there: pytorch.org's).
  const getters = (type, names) => {
    for (const name of names)
      Object.defineProperty(type.prototype, name, { get: { get() { return this['_' + name]; } }.get, configurable: true, enumerable: true });
  };
  getters(Request, ['url', 'method', 'headers', 'signal', 'credentials', 'mode', 'cache', 'redirect', 'referrer']);
  getters(Response, ['status', 'statusText', 'headers', 'url', 'redirected', 'type']);
  getters(Blob, ['type']);
  getters(File, ['name', 'lastModified']);

  // structuredClone: the structured clone algorithm's common cases, cycles included.
  function structuredClone(value, options) {
    const ports = portsOf(options);
    return cloneWith(value, ports, ports.map(movePort));
  }
  // A copy of a value, the ports in it those they've become.
  const cloneWith = (value, ports, now) => {
    const seen = new Map();
    ports.forEach((p, i) => seen.set(p, now[i]));
    const fail = what => { throw domException(what + ' could not be cloned.', 'DataCloneError'); };
    function clone(v) {
      if (v === null || (typeof v !== 'object' && typeof v !== 'function')) {
        if (typeof v === 'symbol') fail('A symbol');
        return v;
      }
      if (typeof v === 'function') fail('A function');
      if (seen.has(v)) return seen.get(v);
      let out;
      if (offscreen.is(v)) {
        if (!ports.canvases || !ports.canvases.includes(v)) fail('An OffscreenCanvas');
        seen.set(v, v);
        return v;   // (it stays in this engine: the same one)
      }
      if (offscreen.isBitmap(v)) { out = offscreen.bitmapFrom(...offscreen.bitmap(v)); seen.set(v, out); if (ports.bitmaps && ports.bitmaps.includes(v)) v.close(); return out; }
      if (typeof ImageData === 'function' && v instanceof ImageData) { out = new ImageData(new Uint8ClampedArray(v.data), v.width, v.height); seen.set(v, out); return out; }
      if (Array.isArray(v)) { out = new Array(v.length); seen.set(v, out); for (let i = 0; i < v.length; i++) if (i in v) out[i] = clone(v[i]); return out; }
      if (v instanceof Date) out = new Date(v.getTime());
      else if (v instanceof RegExp) out = new RegExp(v.source, v.flags);
      else if (v instanceof ArrayBuffer) out = v.slice(0);
      else if (ArrayBuffer.isView(v)) { const C = v.constructor; out = v instanceof DataView ? new DataView(v.buffer.slice(0), v.byteOffset, v.byteLength) : new C(v); }
      else if (v instanceof Map) { out = new Map(); seen.set(v, out); for (const [k, x] of v) out.set(clone(k), clone(x)); return out; }
      else if (v instanceof Set) { out = new Set(); seen.set(v, out); for (const x of v) out.add(clone(x)); return out; }
      else if (v instanceof Error) { out = new (global[v.name] || Error)(v.message); if ('cause' in v) out.cause = clone(v.cause); }
      else if (v instanceof Blob) out = v.slice(0, v.size, v.type);
      else if (v instanceof Boolean || v instanceof Number || v instanceof String) out = Object(v.valueOf());
      else if (typeof Node !== 'undefined' && v instanceof Node) fail('A DOM node');
      else if (v instanceof Promise || v instanceof WeakMap || v instanceof WeakSet || v instanceof MessagePort) fail('This object');
      else { out = {}; seen.set(v, out); for (const k of Object.keys(v)) out[k] = clone(v[k]); return out; }
      seen.set(v, out);
      return out;
    }
    return clone(value);
  };

  // requestIdleCallback: once there's nothing else to do, or by its timeout.
  function requestIdleCallback(cb, options) {
    if (typeof cb !== 'function') throw new TypeError("Failed to execute 'requestIdleCallback' on 'Window': parameter 1 is not of type 'Function'.");
    return whenIdle((late, room) => {
      const end = performance.now() + room;
      cb({ didTimeout: late, timeRemaining: () => Math.max(0, end - performance.now()) });
    }, Number(options?.timeout) || 0);
  }
  function cancelIdleCallback(id) { notIdle(id); }

  // IntersectionObserver and ResizeObserver: each target reported after it's
  // observed, from its laid-out box (enough for lazy loading and layout code to go on).
  function entryRect(el) {
    const r = el.getBoundingClientRect();
    return { x: r.x, y: r.y, width: r.width, height: r.height, top: r.top, left: r.left, right: r.right, bottom: r.bottom };
  }
  // By the last layout, not laid out again for it: what a check after the first goes by.
  // (Each forced a layout of the whole page while it was changing: daum.net's ad widget's
  // targets, polled, took 945 of them in its first seconds, 340 ms.)
  const noRect = { x: 0, y: 0, width: 0, height: 0, top: 0, left: 0, right: 0, bottom: 0 };
  const rectAsLaidOut = global.__xwebRectAsLaidOut;
  delete global.__xwebRectAsLaidOut;
  function entryRectAsLaidOut(el) {
    if (typeof rectAsLaidOut !== 'function') return entryRect(el);
    return rectAsLaidOut(el) || noRect;
  }
  // As a browser says what's newly observed: after the next frame's layout (the turn after
  // its frame callbacks, when it's been laid out and drawn), not laying it out for each.
  // (Or a while on, if no frame comes.) Those asked for meanwhile wait together.
  let layoutWaiters = null;
  function afterLayout(fn) {
    if (layoutWaiters) { layoutWaiters.push(fn); return; }
    layoutWaiters = [fn];
    let done = false;
    const run = () => {
      if (done) return;
      done = true;
      const list = layoutWaiters;
      layoutWaiters = null;
      for (const f of list) f();
    };
    requestAnimationFrame(() => setTimeout(run, 0));
    setTimeout(run, 100);
  }
  // What's observed is looked at again after each layout (the browser says so), and when
  // something's scrolled or the window's another size.
  const liveObservers = new Set();
  const observing = global.__xwebObserving || (() => {}), sizeAsLaidOut = global.__xwebSizeAsLaidOut, crossing = global.__xwebCrossing;
  for (const k of ['__xwebObserving', '__xwebSizeAsLaidOut', '__xwebCrossing']) delete global[k];
  let observerTimer = 0, observerTicks = 0;
  // (One's callback failing is no matter of the next one's.)
  const tellObserver = (o, entries) => { try { o._cb.call(o, entries, o); } catch (e) { setTimeout(() => { throw e; }, 0); } };
  const checkObservers = () => { observing(true); for (const o of Array.from(liveObservers)) o._check(false); };
  observing(checkObservers);
  const live = (o, on) => { if (on) liveObservers.add(o); else liveObservers.delete(o); observing(liveObservers.size > 0); };
  // Polled a while after something's observed, for pages that move as they settle.
  const keepChecking = (restart) => {
    if (restart) observerTicks = 0;
    if (observerTimer || !liveObservers.size || observerTicks >= 40) return;
    observerTimer = setTimeout(function tick() {
      observerTimer = 0;
      ++observerTicks;
      checkObservers();
      keepChecking(false);
    }, 250);
  };
  global.addEventListener('scroll', checkObservers, true);   // (a box's in the page too, which doesn't bubble)
  global.addEventListener('resize', checkObservers);
  const entryClass = () => global.IntersectionObserverEntry;   // (defined further on)
  let ownEntry = null;
  const observerEntry = (init) => new (ownEntry || (ownEntry = entryClass()))(init);
  const rectOf = (x, y, width, height) => ({ x, y, width, height, top: y, left: x, right: x + width, bottom: y + height });
  // IntersectionObserver: how much of each target is in view (in its root's box, or the
  // window, and in every box between that cuts off what it's no room for), said when it's
  // first observed and again whenever that passes one of the thresholds.
  class IntersectionObserver {
    constructor(callback, options) {
      if (typeof callback !== 'function') throw new TypeError('IntersectionObserver needs a callback');
      const o = options || {};
      const set = (k, value) => Object.defineProperty(this, k, { value, enumerable: false, configurable: true, writable: true });
      set('_cb', callback); set('_targets', new Map());   // each one's threshold passed; -1: not looked at yet
      const root = o.root === undefined ? null : o.root;
      if (root !== null && !(root instanceof Element) && !(root instanceof Document)) throw new TypeError("Failed to construct 'IntersectionObserver': member root is not of type (Document or Element).");
      set('_root', root);
      const parts = String(o.rootMargin === undefined ? '0px' : o.rootMargin).trim().split(/\s+/).filter(Boolean);
      const sides = parts.map(p => /^([+-]?(?:\d+\.?\d*|\.\d+)(?:e[+-]?\d+)?)(px|%)$/i.exec(p) || (/^[+-]?0+(?:\.0*)?$/.test(p) ? [p, '0', 'px'] : null));
      if (parts.length > 4 || sides.includes(null)) throw domException("Failed to construct 'IntersectionObserver': rootMargin must be specified in pixels or percent.", 'SyntaxError');
      if (!sides.length) sides.push(['0px', '0', 'px']);
      const four = [sides[0], sides[1] || sides[0], sides[2] || sides[0], sides[3] || sides[1] || sides[0]];
      set('_margin', four.map(m => Number(m[1])).concat(four.map(m => m[2] === '%')));
      set('_marginText', four.map(m => Number(m[1]) + m[2].toLowerCase()).join(' '));
      const t = o.threshold;
      const list = (t === undefined ? [0] : t !== null && typeof t === 'object' && typeof t[Symbol.iterator] === 'function' ? Array.from(t) : [t]).map(Number);
      if (!list.every(Number.isFinite)) throw new TypeError("Failed to construct 'IntersectionObserver': The provided double value is non-finite.");
      if (list.some(v => v < 0 || v > 1)) throw new RangeError("Failed to construct 'IntersectionObserver': Threshold values must be numbers between 0 and 1");
      set('_thresholds', Object.freeze((list.length ? list : [0]).sort((a, b) => a - b)));
    }
    get root() { return this._root; }
    get rootMargin() { return this._marginText; }
    get thresholds() { return this._thresholds; }
    observe(el) {
      if (!(el instanceof Element)) throw new TypeError("Failed to execute 'observe' on 'IntersectionObserver': parameter 1 is not of type 'Element'.");
      if (this._targets.has(el)) return;
      this._targets.set(el, -1);
      live(this, true);
      // (One look for all that are observed at once: a look a target, each at every target,
      // was hundreds times hundreds on youtube.com.)
      if (!this._queued) {
        this._queued = true;
        afterLayout(() => { this._queued = false; this._check(true); });
      }
      keepChecking(true);
    }
    _check(firstOnly) {
      if (!this._targets.size) return;
      const root = this._root instanceof Element ? this._root : null, m = this._margin, steps = this._thresholds;
      let entries = null;
      for (const [target, was] of this._targets) {
        if (firstOnly && was !== -1) continue;
        const ratio = crossing(target, root, false, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
        // (In view is having passed the least of them, as browsers have it.)
        let passed = 0;
        if (ratio >= 0) while (passed < steps.length && steps[passed] <= ratio) ++passed;
        if (passed === was) continue;
        this._targets.set(target, passed);
        const c = crossing(target, root, true, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]);
        (entries || (entries = [])).push(observerEntry({ target, isIntersecting: passed > 0, intersectionRatio: Math.max(0, ratio), boundingClientRect: entryRectAsLaidOut(target),
                       intersectionRect: ratio < 0 ? noRect : rectOf(c[1], c[2], c[3], c[4]), rootBounds: rectOf(c[5], c[6], c[7], c[8]), time: performance.now() }));
      }
      if (entries) tellObserver(this, entries);
    }
    unobserve(el) { this._targets.delete(el); if (!this._targets.size) live(this, false); }
    disconnect() { this._targets.clear(); live(this, false); }
    takeRecords() { return []; }
  }
  // Its entries are ResizeObserverEntry objects (a page checks `instanceof` or that the
  // class is there: nexon.com's banner script stopped on ResizeObserverEntry undefined).
  // The rest of console, quietly (tving.com's app cleared the console first, and stopped
  // there: console.clear wasn't a function).
  {
    const c = global.console, counts = new Map(), timers = new Map();
    const add = (name, fn) => { if (typeof c[name] !== 'function') Object.defineProperty(c, name, { value: fn, writable: true, configurable: true, enumerable: true }); };
    for (const name of ['clear', 'group', 'groupCollapsed', 'groupEnd', 'profile', 'profileEnd', 'timeStamp', 'context']) add(name, function () {});
    add('table', function (...a) { c.log(...a); });
    add('dir', function (...a) { c.log(...a); });
    add('dirxml', function (...a) { c.log(...a); });
    add('assert', function (cond, ...a) { if (!cond) c.error('Assertion failed:', ...a); });
    add('count', function (label = 'default') { const n = (counts.get(label) || 0) + 1; counts.set(label, n); c.log(label + ': ' + n); });
    add('countReset', function (label = 'default') { counts.delete(label); });
    add('time', function (label = 'default') { timers.set(label, performance.now()); });
    add('timeLog', function (label = 'default', ...a) { if (timers.has(label)) c.log(label + ': ' + (performance.now() - timers.get(label)) + ' ms', ...a); });
    add('timeEnd', function (label = 'default') { if (timers.has(label)) { c.log(label + ': ' + (performance.now() - timers.get(label)) + ' ms'); timers.delete(label); } });
  }
  const resizeKey = {};
  class ResizeObserverSize {
    constructor(key, inlineSize, blockSize) { if (key !== resizeKey) throw new TypeError('Illegal constructor'); this.inlineSize = inlineSize; this.blockSize = blockSize; }
  }
  class ResizeObserverEntry {
    constructor(key, target, border, content) {
      if (key !== resizeKey) throw new TypeError('Illegal constructor');
      const size = (w, h) => Object.freeze([new ResizeObserverSize(resizeKey, w, h)]), ratio = global.devicePixelRatio || 1;
      this.target = target; this.contentRect = rectOf(content[0], content[1], content[2], content[3]);
      this.borderBoxSize = size(border[0], border[1]); this.contentBoxSize = size(content[2], content[3]);
      this.devicePixelContentBoxSize = size(Math.round(content[2] * ratio), Math.round(content[3] * ratio));
    }
  }
  // What's in an element's border box of that size: x and y (from its padding's edge), width, height.
  const contentIn = (el, w, h) => {
    if (!w && !h || (el.namespaceURI === 'http://www.w3.org/2000/svg' && el.localName !== 'svg')) return [0, 0, w, h];
    const s = getComputedStyle(el), px = (k) => parseFloat(s[k]) || 0;
    const l = px('paddingLeft'), t = px('paddingTop');
    return [l, t, Math.max(0, w - l - px('paddingRight') - px('borderLeftWidth') - px('borderRightWidth')),
            Math.max(0, h - t - px('paddingBottom') - px('borderTopWidth') - px('borderBottomWidth'))];
  };
  // ResizeObserver: each target's size, when it's first observed and whenever it's another
  // (it was said the once: what followed its box's size stayed as it had been at first).
  class ResizeObserver {
    constructor(callback) {
      if (typeof callback !== 'function') throw new TypeError('ResizeObserver needs a callback');
      const set = (k, value) => Object.defineProperty(this, k, { value, enumerable: false, configurable: true, writable: true });
      set('_cb', callback); set('_targets', new Map()); set('_queued', false);
    }
    observe(el, options) {
      if (!(el instanceof Element)) throw new TypeError("Failed to execute 'observe' on 'ResizeObserver': parameter 1 is not of type 'Element'.");
      const box = options && options.box !== undefined ? String(options.box) : 'content-box';
      if (!['content-box', 'border-box', 'device-pixel-content-box'].includes(box)) throw new TypeError("Failed to execute 'observe' on 'ResizeObserver': '" + box + "' is not a valid enum value of type ResizeObserverBoxOptions.");
      const had = this._targets.get(el);
      if (had && had.box === box) return;
      this._targets.delete(el);
      this._targets.set(el, { box, w: -1, h: -1, cw: -1, ch: -1 });
      live(this, true);
      keepChecking(true);
      if (this._queued) return;
      this._queued = true;
      setTimeout(() => { this._queued = false; this._check(true); }, 0);
    }
    _check(firstOnly) {
      let entries = null;
      for (const [target, was] of this._targets) {
        const first = was.w < 0;
        if (firstOnly !== first) continue;   // (a new one waits for its own turn)
        // (Laid out for the first: it may have been put in just now.)
        if (first) target.getBoundingClientRect();
        const now = sizeAsLaidOut(target, was.w, was.h);
        if (!now) continue;
        was.w = now[0]; was.h = now[1];
        const content = contentIn(target, now[0], now[1]);
        // (Its padding alone grew: another border box, the same content.)
        if (!first && was.box !== 'border-box' && content[2] === was.cw && content[3] === was.ch) continue;
        was.cw = content[2]; was.ch = content[3];
        (entries || (entries = [])).push(new ResizeObserverEntry(resizeKey, target, now, content));
      }
      if (entries) tellObserver(this, entries);
    }
    unobserve(el) { this._targets.delete(el); if (!this._targets.size) live(this, false); }
    disconnect() { this._targets.clear(); live(this, false); }
  }

  // PerformanceObserver and the performance timeline: there are no entries to give, but
  // pages that ask get the shape they expect.
  class PerformanceObserver {
    constructor(callback) { if (typeof callback !== 'function') throw new TypeError('PerformanceObserver needs a callback'); this._cb = callback; }
    observe() {}
    disconnect() {}
    takeRecords() { return []; }
    static get supportedEntryTypes() { return []; }
  }
  if (global.performance) {
    const perf = global.performance;
    const marks = [];
    if (!perf.mark) perf.mark = (name, options = {}) => { const e = { name, entryType: 'mark', startTime: options.startTime ?? perf.now(), duration: 0, detail: options.detail ?? null }; marks.push(e); return e; };
    if (!perf.measure) perf.measure = (name, start, end) => {
      const at = n => typeof n === 'string' ? (marks.filter(m => m.name === n).pop() || { startTime: 0 }).startTime : (n ?? perf.now());
      const s0 = typeof start === 'object' && start ? at(start.start) : at(start ?? 0), s1 = typeof start === 'object' && start ? at(start.end) : at(end);
      const e = { name, entryType: 'measure', startTime: s0, duration: s1 - s0 }; marks.push(e); return e;
    };
    if (!perf.getEntries) perf.getEntries = () => marks.slice();
    if (!perf.getEntriesByType) perf.getEntriesByType = t => marks.filter(m => m.entryType === t);
    if (!perf.getEntriesByName) perf.getEntriesByName = (n, t) => marks.filter(m => m.name === n && (!t || m.entryType === t));
    if (!perf.clearMarks) perf.clearMarks = n => { for (let i = marks.length; i--;) if (marks[i].entryType === 'mark' && (n === undefined || marks[i].name === n)) marks.splice(i, 1); };
    if (!perf.clearMeasures) perf.clearMeasures = n => { for (let i = marks.length; i--;) if (marks[i].entryType === 'measure' && (n === undefined || marks[i].name === n)) marks.splice(i, 1); };
    if (!perf.timeOrigin) perf.timeOrigin = Date.now() - perf.now();
    // The page's own load, as a navigation entry and the older timing object. We don't
    // measure the network phases, so they all happen at the start.
    const origin = perf.timeOrigin;
    const nav = {
      name: String(location.href), entryType: 'navigation', initiatorType: 'navigation', startTime: 0, duration: 0, type: 'navigate',
      redirectCount: 0, nextHopProtocol: 'http/1.1', workerStart: 0, redirectStart: 0, redirectEnd: 0, fetchStart: 0, domainLookupStart: 0,
      domainLookupEnd: 0, connectStart: 0, secureConnectionStart: 0, connectEnd: 0, requestStart: 0, responseStart: 0, responseEnd: 0,
      transferSize: 0, encodedBodySize: 0, decodedBodySize: 0, serverTiming: [],
      domInteractive: 0, domContentLoadedEventStart: 0, domContentLoadedEventEnd: 0, domComplete: 0, loadEventStart: 0, loadEventEnd: 0,
      toJSON() { return Object.assign({}, this); },
    };
    document.addEventListener('DOMContentLoaded', () => { const t = perf.now(); nav.domInteractive = nav.domContentLoadedEventStart = nav.domContentLoadedEventEnd = t; });
    global.addEventListener('load', () => { const t = perf.now(); nav.domComplete = nav.loadEventStart = t; setTimeout(() => { nav.loadEventEnd = nav.duration = perf.now(); }, 0); });
    // The entry interfaces, for instanceof (Reddit checks PerformanceNavigationTiming).
    class PerformanceEntry { toJSON() { return Object.assign({}, this); } }
    class PerformanceResourceTiming extends PerformanceEntry {}
    class PerformanceNavigationTiming extends PerformanceResourceTiming {}
    class PerformanceMark extends PerformanceEntry {}
    class PerformanceMeasure extends PerformanceEntry {}
    class PerformancePaintTiming extends PerformanceEntry {}
    for (const [name, C] of Object.entries({ PerformanceEntry, PerformanceResourceTiming, PerformanceNavigationTiming, PerformanceMark,
                                             PerformanceMeasure, PerformancePaintTiming }))
      if (!global[name]) Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
    Object.setPrototypeOf(nav, global.PerformanceNavigationTiming.prototype);
    const typed = (e) => {
      if (e && typeof e === 'object' && Object.getPrototypeOf(e) === Object.prototype)
        Object.setPrototypeOf(e, e.entryType === 'mark' ? global.PerformanceMark.prototype : e.entryType === 'measure' ? global.PerformanceMeasure.prototype : global.PerformanceEntry.prototype);
      return e;
    };
    const all = () => [nav].concat(marks.map(typed));
    perf.getEntries = () => all();
    perf.getEntriesByType = t => all().filter(m => m.entryType === t);
    perf.getEntriesByName = (n, t) => all().filter(m => m.name === n && (!t || m.entryType === t));
    // Resource timing: no entries are kept, so the buffer's size is only remembered.
    if (!perf.setResourceTimingBufferSize) perf.setResourceTimingBufferSize = () => {};
    if (!perf.clearResourceTimings) perf.clearResourceTimings = () => {};
    if (!perf.timing) {
      const timing = {};
      for (const k of ['navigationStart', 'unloadEventStart', 'unloadEventEnd', 'redirectStart', 'redirectEnd', 'fetchStart', 'domainLookupStart',
                       'domainLookupEnd', 'connectStart', 'connectEnd', 'secureConnectionStart', 'requestStart', 'responseStart', 'responseEnd',
                       'domLoading', 'domInteractive', 'domContentLoadedEventStart', 'domContentLoadedEventEnd', 'domComplete',
                       'loadEventStart', 'loadEventEnd'])
        Object.defineProperty(timing, k, { enumerable: true, get() {
          if (/^(unload|redirect)/.test(k)) return 0;                       // none happened
          if (/^(domInteractive|domContentLoaded|domComplete|loadEvent)/.test(k)) return nav[k] ? Math.round(origin + nav[k]) : 0;   // not yet: 0
          return Math.round(origin);                                        // the network phases, and domLoading
        } });
      timing.toJSON = function () { const o = {}; for (const k in this) if (k !== 'toJSON') o[k] = this[k]; return o; };
      perf.timing = timing;
    }
    if (!perf.navigation) perf.navigation = { type: 0, redirectCount: 0, TYPE_NAVIGATE: 0, TYPE_RELOAD: 1, TYPE_BACK_FORWARD: 2, TYPE_RESERVED: 255 };
  }

  // The legacy event initialisers, for events made by document.createEvent.
  if (typeof Event === 'function') {
    const init = (e, type, bubbles, cancelable) => {
      if (typeof e.initEvent === 'function') e.initEvent(type, bubbles, cancelable);
    };
    const set = (e, k, v) => { try { Object.defineProperty(e, k, { value: v, enumerable: true, configurable: true, writable: true }); } catch (x) {} };
    Event.prototype.initCustomEvent = function initCustomEvent(type, bubbles, cancelable, detail) {
      init(this, type, bubbles, cancelable); set(this, 'detail', detail === undefined ? null : detail);
    };
    Event.prototype.initUIEvent = function initUIEvent(type, bubbles, cancelable, view, detail) {
      init(this, type, bubbles, cancelable); set(this, 'view', view ?? null); set(this, 'detail', detail | 0);
    };
    Event.prototype.initMouseEvent = function initMouseEvent(type, bubbles, cancelable, view, detail, sx, sy, cx, cy, ctrl, alt, shift, meta, button, related) {
      init(this, type, bubbles, cancelable);
      const v = { view: view ?? null, detail: detail | 0, screenX: sx | 0, screenY: sy | 0, clientX: cx | 0, clientY: cy | 0, ctrlKey: !!ctrl,
                  altKey: !!alt, shiftKey: !!shift, metaKey: !!meta, button: button | 0, relatedTarget: related ?? null };
      for (const k in v) set(this, k, v[k]);
    };
    Event.prototype.initKeyboardEvent = function initKeyboardEvent(type, bubbles, cancelable, view, key, location, ctrl, alt, shift, meta) {
      init(this, type, bubbles, cancelable);
      const v = { view: view ?? null, key: key ?? '', location: location | 0, ctrlKey: !!ctrl, altKey: !!alt, shiftKey: !!shift, metaKey: !!meta };
      for (const k in v) set(this, k, v[k]);
    };
  }

  // element.dataset: live, a data-* attribute per camel-cased name.
  if (typeof HTMLElement === 'function' && typeof Proxy === 'function') {
    const sets = new WeakMap();
    const attrOf = (k) => 'data-' + String(k).replace(/[A-Z]/g, c => '-' + c.toLowerCase());
    const keyOf = (a) => a.slice(5).replace(/-([a-z])/g, (m, c) => c.toUpperCase());
    // (Instagram asks `dataset instanceof DOMStringMap`.)
    class DOMStringMap { constructor() { throw new TypeError('Illegal constructor'); } }
    Object.defineProperty(global, 'DOMStringMap', { value: DOMStringMap, writable: true, configurable: true });
    const datasetOf = function () {
      const el = this;
      let d = sets.get(el);
      if (d) return d;
      d = new Proxy(Object.create(DOMStringMap.prototype), {
        get(_, k) { if (typeof k !== 'string') return undefined; const v = el.getAttribute(attrOf(k)); return v === null ? undefined : v; },
        set(_, k, v) { if (typeof k === 'string') el.setAttribute(attrOf(k), String(v)); return true; },
        has(_, k) { return typeof k === 'string' && el.hasAttribute(attrOf(k)); },
        deleteProperty(_, k) { if (typeof k === 'string') el.removeAttribute(attrOf(k)); return true; },
        ownKeys() { return Array.from(el.attributes).map(a => a.name).filter(n => n.startsWith('data-')).map(keyOf); },
        getOwnPropertyDescriptor(_, k) {
          if (typeof k !== 'string') return undefined;
          const v = el.getAttribute(attrOf(k));
          return v === null ? undefined : { value: v, writable: true, enumerable: true, configurable: true };
        },
      });
      sets.set(el, d);
      return d;
    };
    Object.defineProperty(Element.prototype, 'dataset', { get: datasetOf, configurable: true, enumerable: true });
  }

  // The global's event handler properties, as null until set ('onsubmit' in window).
  for (const t of ['abort', 'blur', 'cancel', 'change', 'click', 'close', 'contextmenu', 'dblclick', 'drag', 'dragend', 'dragenter', 'dragleave',
                   'dragover', 'dragstart', 'drop', 'error', 'focus', 'input', 'invalid', 'keydown', 'keypress', 'keyup', 'load', 'mousedown',
                   'mouseenter', 'mouseleave', 'mousemove', 'mouseout', 'mouseover', 'mouseup', 'pointerdown', 'pointermove', 'pointerup',
                   'reset', 'resize', 'scroll', 'scrollend', 'select', 'selectionchange', 'selectstart', 'submit', 'toggle', 'wheel', 'beforeunload', 'hashchange', 'message', 'offline',
                   'online', 'pagehide', 'pageshow', 'popstate', 'storage', 'unload', 'unhandledrejection', 'animationend', 'transitionend'])
    if (!(('on' + t) in global)) global['on' + t] = null;
  // And an element's and the document's: which events there are is asked by them (Google Maps
  // zoomed by the wheel only with 'onwheel' in a <div>). Set, one is the element's own.
  for (const C of [HTMLElement, global.SVGElement, Document])
    if (typeof C === 'function')
      for (const t of ['abort', 'animationcancel', 'animationend', 'animationiteration', 'animationstart', 'auxclick', 'blur', 'cancel', 'canplay',
                       'canplaythrough', 'change', 'click', 'close', 'contextmenu', 'dblclick', 'drag', 'dragend', 'dragenter', 'dragleave', 'dragover',
                       'dragstart', 'drop', 'durationchange', 'emptied', 'ended', 'error', 'focus', 'gotpointercapture', 'input', 'invalid', 'keydown',
                       'keypress', 'keyup', 'load', 'loadeddata', 'loadedmetadata', 'loadstart', 'lostpointercapture', 'mousedown', 'mouseenter',
                       'mouseleave', 'mousemove', 'mouseout', 'mouseover', 'mouseup', 'pause', 'play', 'playing', 'pointercancel', 'pointerdown',
                       'pointerenter', 'pointerleave', 'pointermove', 'pointerout', 'pointerover', 'pointerup', 'progress', 'ratechange', 'reset',
                       'resize', 'scroll', 'scrollend', 'seeked', 'seeking', 'select', 'selectionchange', 'selectstart', 'submit', 'timeupdate', 'toggle', 'transitioncancel', 'transitionend',
                       'transitionrun', 'transitionstart', 'volumechange', 'waiting', 'wheel'])
        if (!(('on' + t) in C.prototype)) Object.defineProperty(C.prototype, 'on' + t, { value: null, writable: true, configurable: true, enumerable: true });

  // A body's onload, onresize and so on are its window's.
  for (const t of ['load', 'resize', 'scroll', 'focus', 'blur', 'error', 'unload', 'beforeunload', 'hashchange', 'popstate', 'message',
                   'messageerror', 'storage', 'online', 'offline', 'pageshow', 'pagehide', 'beforeprint', 'afterprint', 'languagechange',
                   'rejectionhandled', 'unhandledrejection'])
    Object.defineProperty(HTMLBodyElement.prototype, 'on' + t, {
      get() { const w = this.ownerDocument && this.ownerDocument.defaultView; return (w && w['on' + t]) || null; },
      set(f) { const w = this.ownerDocument && this.ownerDocument.defaultView; if (w) w['on' + t] = typeof f === 'function' ? f : null; },
      configurable: true, enumerable: true });

  // Live lists: childNodes, children and getElementsBy* follow the tree as it changes
  // (for (; list.length; ) frag.appendChild(list[0]) must end). Each is a view, kept for
  // its node, whose contents are looked up again once the tree has changed.
  let liveList = (node, key, compute) => compute();
  // Such lists by name too, and written to (`more`: { named(items, k), set(k, v) }); whether
  // any element was ever called so (known from Window's part on).
  let liveNamed = (node, key, compute, more) => compute(), everNamed = () => true;
  if (global.__xwebDomVersion && typeof Node === 'function') {
    const version = global.__xwebDomVersion;
    delete global.__xwebDomVersion;
    const listProto = Object.getPrototypeOf(document.createElement('div').childNodes);
    // (A name that doesn't start with a digit isn't one: no number made of it to find that out.)
    const isIndex = (k) => typeof k === 'string' && k.charCodeAt(0) >= 48 && k.charCodeAt(0) <= 57 && String(k >>> 0) === k;
    const live = (compute, more) => {
      let cache = null, at = -1;
      const now = () => { const v = version(); if (!cache || v !== at) { cache = compute(); at = v; } return cache; };
      const target = Object.setPrototypeOf([], more ? more.methods : listProto);
      return new Proxy(target, {
        get(t, k, r) {
          if (k === 'length') return now().length;
          if (isIndex(k)) return now()[+k];
          if (more && typeof k === 'string' && !Object.hasOwn(listProto, k) && !Object.hasOwn(more.methods, k) && k !== 'constructor' && everNamed(k)) {
            const v = more.named(now(), k);
            if (v !== undefined) return v;
          }
          return Reflect.get(t, k, r);
        },
        has(t, k) { return k === 'length' || (isIndex(k) ? +k < now().length : Reflect.has(t, k) || !!more && typeof k === 'string' && everNamed(k) && more.named(now(), k) !== undefined); },
        ownKeys() { return Array.from(now().keys(), String).concat(['length']); },
        getOwnPropertyDescriptor(t, k) {
          if (k === 'length') return { value: now().length, writable: true, enumerable: false, configurable: false };
          if (isIndex(k) && +k < now().length) return { value: now()[+k], writable: false, enumerable: true, configurable: true };
          return undefined;
        },
        set(t, k, v) { if (more?.set && (k === 'length' || isIndex(k) || k === 'selectedIndex')) more.set(k, v); return true; },
        defineProperty() { return false; },
        deleteProperty() { return false; },
      });
    };
    const kept = new WeakMap();
    const keptFor = (node, key, make) => {
      let m = kept.get(node);
      if (!m) { m = new Map(); kept.set(node, m); }
      let l = m.get(key);
      if (!l) { l = make(); if (m.size < 64) m.set(key, l); }
      return l;
    };
    liveNamed = (node, key, compute, more) => keptFor(node, key, () => live(compute, more));
    const liveGetter = (proto, name) => {
      const d = Object.getOwnPropertyDescriptor(proto, name);
      if (!d || !d.get) return;
      const orig = d.get;
      Object.defineProperty(proto, name, { get() { const node = this; return keptFor(node, name, () => live(() => orig.call(node))); },
                                           configurable: true, enumerable: d.enumerable });
    };
    const liveMethod = (proto, name) => {
      const orig = proto[name];
      if (typeof orig !== 'function') return;
      proto[name] = function (...args) {
        const node = this;
        orig.apply(node, args);   // its own checks, and errors, first
        return keptFor(node, name + '\u0000' + args.map(String).join('\u0000'), () => live(() => orig.apply(node, args)));
      };
    };
    liveGetter(Node.prototype, 'childNodes');
    for (const P of [Element.prototype, Document.prototype, DocumentFragment.prototype]) {
      liveGetter(P, 'children');
      if (P !== DocumentFragment.prototype) { liveMethod(P, 'getElementsByTagName'); liveMethod(P, 'getElementsByClassName'); }
    }
    liveMethod(Document.prototype, 'getElementsByName');
    liveList = (node, key, compute) => keptFor(node, key, () => live(compute));
  }

  // Streams (WHATWG): a ReadableStream with its default controller and reader, tee, pipes
  // and async iteration; WritableStream and TransformStream enough to pipe through. Chunks
  // are counted, not sized, unless a strategy says how.
  if (typeof global.ReadableStream !== 'function') {
    const S = Symbol('stream');
    class ReadableStreamDefaultController {
      constructor() { throw new TypeError('Illegal constructor'); }
      get desiredSize() { const st = this[S]; return st.state === 'errored' ? null : st.state === 'closed' ? 0 : st.hwm - st.queueSize; }
      enqueue(chunk) {
        const st = this[S];
        if (st.closeRequested || st.state !== 'readable') throw new TypeError('the stream is closed or errored');
        if (st.reads.length) { st.reads.shift().resolve({ value: chunk, done: false }); }
        else { const size = st.size ? Number(st.size(chunk)) : 1; st.queue.push([chunk, size]); st.queueSize += size; }
        pull(st);
      }
      close() {
        const st = this[S];
        if (st.closeRequested || st.state !== 'readable') throw new TypeError('the stream is already closing');
        st.closeRequested = true;
        if (!st.queue.length) finish(st);
      }
      error(e) { if (this[S].state === 'readable') fail(this[S], e); }
    }
    const finish = (st) => {
      st.state = 'closed';
      for (const r of st.reads.splice(0)) r.resolve({ value: undefined, done: true });
      if (st.reader) st.reader[S].closed.resolve();
    };
    const fail = (st, e) => {
      st.state = 'errored'; st.error = e; st.queue = []; st.queueSize = 0;
      for (const r of st.reads.splice(0)) r.reject(e);
      if (st.reader) { const c = st.reader[S].closed; c.promise.catch(() => {}); c.reject(e); }
    };
    const pull = (st) => {
      if (!st.started || st.state !== 'readable' || st.closeRequested || !st.source.pull) return;
      if (st.hwm - st.queueSize <= 0 && !st.reads.length) return;
      if (st.pulling) { st.pullAgain = true; return; }
      st.pulling = true;
      Promise.resolve().then(() => st.source.pull.call(st.sourceObject, st.controller)).then(() => {
        st.pulling = false;
        if (st.pullAgain) { st.pullAgain = false; pull(st); }
      }, e => fail(st, e));
    };
    const deferred = () => { const d = {}; d.promise = new Promise((res, rej) => { d.resolve = res; d.reject = rej; }); return d; };
    class ReadableStreamDefaultReader {
      constructor(stream) {
        if (!(stream instanceof ReadableStream)) throw new TypeError('not a ReadableStream');
        const st = stream[S];
        if (st.reader) throw new TypeError('the stream is locked');
        st.reader = this;
        const closed = deferred();
        this[S] = { st, closed };
        if (st.state === 'closed') closed.resolve();
        else if (st.state === 'errored') { closed.promise.catch(() => {}); closed.reject(st.error); }
      }
      get closed() { return this[S].closed.promise; }
      read() {
        const st = this[S].st;
        if (!st) return Promise.reject(new TypeError('the reader was released'));
        if (st.state === 'errored') return Promise.reject(st.error);
        if (st.queue.length) {
          const [value, size] = st.queue.shift();
          st.queueSize -= size;
          if (st.closeRequested && !st.queue.length) finish(st); else pull(st);
          return Promise.resolve({ value, done: false });
        }
        if (st.state === 'closed') return Promise.resolve({ value: undefined, done: true });
        const d = deferred();
        st.reads.push(d);
        pull(st);
        return d.promise;
      }
      cancel(reason) { const st = this[S].st; return st ? cancel(st, reason) : Promise.reject(new TypeError('the reader was released')); }
      releaseLock() {
        const st = this[S].st;
        if (!st) return;
        for (const r of st.reads.splice(0)) r.reject(new TypeError('the reader was released'));
        if (st.state === 'readable') { const c = this[S].closed; c.promise.catch(() => {}); c.reject(new TypeError('the reader was released')); }
        st.reader = null;
        this[S].st = null;
      }
    }
    const cancel = (st, reason) => {
      if (st.state === 'closed') return Promise.resolve();
      if (st.state === 'errored') return Promise.reject(st.error);
      st.queue = []; st.queueSize = 0;
      finish(st);
      return Promise.resolve(st.source.cancel ? st.source.cancel.call(st.sourceObject, reason) : undefined).then(() => undefined);
    };
    class ReadableStream {
      constructor(source = {}, strategy = {}) {
        if (source === null) throw new TypeError('the source must be an object');
        if (source.type === 'bytes') { /* read as a default stream: chunks come as they're enqueued */ }
        const controller = Object.create(ReadableStreamDefaultController.prototype);
        const hwm = strategy.highWaterMark === undefined ? 1 : Number(strategy.highWaterMark);
        if (Number.isNaN(hwm) || hwm < 0) throw new RangeError('invalid highWaterMark');
        const st = { state: 'readable', queue: [], queueSize: 0, reads: [], reader: null, closeRequested: false, started: false,
                     pulling: false, pullAgain: false, hwm, size: strategy.size, controller, sourceObject: source,
                     source: { pull: source.pull, cancel: source.cancel } };
        controller[S] = st;
        this[S] = st;
        Promise.resolve(source.start ? source.start.call(source, controller) : undefined).then(() => { st.started = true; pull(st); }, e => fail(st, e));
      }
      get locked() { return !!this[S].reader; }
      getReader(options) {
        if (options && options.mode === 'byob') throw new TypeError('byob readers are not supported');
        return new ReadableStreamDefaultReader(this);
      }
      cancel(reason) { return this[S].reader ? Promise.reject(new TypeError('the stream is locked')) : cancel(this[S], reason); }
      tee() {
        const reader = this.getReader();
        let canceled = 0, reading = false;
        const branches = [];
        const pump = () => {
          if (reading) return Promise.resolve();
          reading = true;
          return reader.read().then(({ value, done }) => {
            reading = false;
            for (const b of branches) if (!b.canceled) { if (done) b.c.close(); else b.c.enqueue(value); }
          }, e => { for (const b of branches) b.c.error(e); });
        };
        for (let i = 0; i < 2; i++) {
          const b = { canceled: false, c: null };
          branches.push(b);
        }
        return branches.map(b => new ReadableStream({
          start(c) { b.c = c; },
          pull: pump,
          cancel: (r) => { b.canceled = true; if (++canceled === 2) return reader.cancel(r); },
        }));
      }
      pipeTo(dest, options = {}) {
        const reader = this.getReader();
        const writer = dest.getWriter();
        return new Promise((resolve, reject) => {
          const step = () => reader.read().then(({ value, done }) => {
            if (done) {
              reader.releaseLock(); writer.releaseLock();
              return (options.preventClose ? Promise.resolve() : dest.close()).then(resolve, reject);
            }
            return writer.write(value).then(step);
          }, e => { reader.releaseLock(); writer.releaseLock(); if (!options.preventAbort) dest.abort(e); reject(e); });
          step().catch(e => { reader.releaseLock(); writer.releaseLock(); if (!options.preventCancel) this.cancel(e); reject(e); });
        });
      }
      pipeThrough({ writable, readable }, options) { this.pipeTo(writable, options).catch(() => {}); return readable; }
      values({ preventCancel = false } = {}) {
        const reader = this.getReader();
        return {
          next: () => reader.read().then(r => { if (r.done) reader.releaseLock(); return r; }),
          return: (value) => { if (!preventCancel) reader.cancel(value); reader.releaseLock(); return Promise.resolve({ value, done: true }); },
          [Symbol.asyncIterator]() { return this; },
        };
      }
      [Symbol.asyncIterator](options) { return this.values(options); }
      static from(iterable) {
        const it = iterable[Symbol.asyncIterator] ? iterable[Symbol.asyncIterator]() : iterable[Symbol.iterator]();
        return new ReadableStream({
          pull(c) { return Promise.resolve(it.next()).then(r => (r.done ? c.close() : c.enqueue(r.value))); },
          cancel(r) { if (it.return) return it.return(r); },
        });
      }
    }
    class WritableStream {
      constructor(sink = {}) {
        const st = this[S] = { state: 'writable', writer: null, chain: Promise.resolve(), sink };
        const controller = { error: (e) => { st.state = 'errored'; st.error = e; }, signal: undefined };
        st.controller = controller;
        st.chain = Promise.resolve(sink.start ? sink.start.call(sink, controller) : undefined);
      }
      get locked() { return !!this[S].writer; }
      getWriter() {
        const st = this[S];
        if (st.writer) throw new TypeError('the stream is locked');
        const stream = this;
        const writer = {
          get desiredSize() { return st.state === 'writable' ? 1 : 0; },
          get ready() { return Promise.resolve(); },
          get closed() { return st.closedPromise || (st.closedPromise = new Promise((res, rej) => { st.onClosed = res; st.onErrored = rej; })); },
          write(chunk) {
            if (st.state !== 'writable') return Promise.reject(st.error || new TypeError('the stream is closed'));
            return (st.chain = st.chain.then(() => (st.sink.write ? st.sink.write.call(st.sink, chunk, st.controller) : undefined)).then(() => undefined));
          },
          close() { return stream.close(); },
          abort(r) { return stream.abort(r); },
          releaseLock() { st.writer = null; },
        };
        st.writer = writer;
        return writer;
      }
      close() {
        const st = this[S];
        if (st.state !== 'writable') return Promise.reject(new TypeError('the stream is closed'));
        st.state = 'closing';
        return (st.chain = st.chain.then(() => (st.sink.close ? st.sink.close.call(st.sink) : undefined)).then(() => { st.state = 'closed'; if (st.onClosed) st.onClosed(); }));
      }
      abort(reason) {
        const st = this[S];
        st.state = 'errored'; st.error = reason;
        if (st.onErrored) st.onErrored(reason);
        return Promise.resolve(st.sink.abort ? st.sink.abort.call(st.sink, reason) : undefined).then(() => undefined);
      }
    }
    class TransformStream {
      constructor(transformer = {}) {
        let rc;
        this.readable = new ReadableStream({ start(c) { rc = c; } });
        const controller = {
          enqueue: (chunk) => rc.enqueue(chunk), error: (e) => rc.error(e), terminate: () => rc.close(),
          get desiredSize() { return rc.desiredSize; },
        };
        if (transformer.start) transformer.start.call(transformer, controller);
        // What goes wrong in it is told at its other end too, or who reads there waits for good.
        const failing = (f) => new Promise(done => done(f())).catch(e => { try { rc.error(e); } catch (x) {} throw e; });
        this.writable = new WritableStream({
          write: (chunk) => failing(() => (transformer.transform ? transformer.transform.call(transformer, chunk, controller) : controller.enqueue(chunk))),
          close: () => failing(() => (transformer.flush ? transformer.flush.call(transformer, controller) : undefined)).then(() => { try { rc.close(); } catch (e) {} }),
          abort: (r) => rc.error(r),
        });
      }
    }
    // Text to UTF-8 bytes and back, a chunk at a time (React Router's single fetch
    // streams its data through one: ohou.se's page was blank without it).
    class TextEncoderStream extends TransformStream {
      constructor() {
        const encoder = new TextEncoder();
        super({ transform(chunk, c) { const s = String(chunk); if (s) c.enqueue(encoder.encode(s)); } });
      }
      get encoding() { return 'utf-8'; }
    }
    class TextDecoderStream extends TransformStream {
      constructor(label = 'utf-8', options = {}) {
        const decoder = new TextDecoder(label, options);
        const utf8 = decoder.encoding === 'utf-8';
        let pending = new Uint8Array(0);   // a UTF-8 character's first bytes, its rest in the next chunk
        super({
          transform(chunk, c) {
            let b = chunk instanceof Uint8Array ? chunk : ArrayBuffer.isView(chunk) ? new Uint8Array(chunk.buffer, chunk.byteOffset, chunk.byteLength) : new Uint8Array(chunk);
            if (pending.length) { const both = new Uint8Array(pending.length + b.length); both.set(pending); both.set(b, pending.length); b = both; }
            let end = b.length;
            if (utf8) {
              let i = end - 1, back = 0;
              while (i >= 0 && back < 3 && (b[i] & 0xC0) === 0x80) { --i; ++back; }
              if (i >= 0) {
                const lead = b[i], need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
                if (end - i < need) end = i;
              }
            }
            pending = b.slice(end);
            const s = decoder.decode(b.subarray(0, end));
            if (s) c.enqueue(s);
          },
          flush(c) { if (pending.length) { const s = decoder.decode(pending); if (s) c.enqueue(s); } },
        });
        this._decoder = decoder;
      }
      get encoding() { return this._decoder.encoding; }
      get fatal() { return this._decoder.fatal; }
      get ignoreBOM() { return this._decoder.ignoreBOM; }
    }
    // Bytes packed and unpacked (gzip, deflate) as they pass: 3D pages unpack their models
    // and map tiles by it.
    const zip = global.__xwebZip;
    const zipper = (format, unpack) => {
      const step = zip(String(format), unpack);
      if (!step) throw new TypeError(`Unsupported compression format: '${format}'`);
      const pass = (c, data, last) => {
        for (;;) {
          const out = step(data, last);
          if (!out) throw new TypeError(unpack ? 'The compressed data was not valid.' : 'The data could not be compressed.');
          if (!out.byteLength) return;
          c.enqueue(new Uint8Array(out));
          data = undefined;
        }
      };
      return {
        transform(chunk, c) {
          if (!(chunk instanceof ArrayBuffer) && !ArrayBuffer.isView(chunk)) throw new TypeError('The chunk is not a BufferSource');
          pass(c, chunk, false);
        },
        flush(c) { pass(c, undefined, true); },
      };
    };
    class CompressionStream extends TransformStream { constructor(format) { super(zipper(format, false)); } }
    class DecompressionStream extends TransformStream { constructor(format) { super(zipper(format, true)); } }
    class CountQueuingStrategy { constructor({ highWaterMark }) { this.highWaterMark = highWaterMark; } size() { return 1; } }
    class ByteLengthQueuingStrategy { constructor({ highWaterMark }) { this.highWaterMark = highWaterMark; } size(c) { return c.byteLength; } }
    for (const C of [ReadableStream, ReadableStreamDefaultReader, ReadableStreamDefaultController, WritableStream, TransformStream,
                     TextEncoderStream, TextDecoderStream, CompressionStream, DecompressionStream, CountQueuingStrategy, ByteLengthQueuingStrategy])
      Object.defineProperty(global, C.name, { value: C, writable: true, configurable: true });
  }

  // What's one character to a reader, from `i` on: a letter with its marks, a syllable of
  // several Hangul letters, a flag, a family joined of several emoji.
  const graphemeAt = (text, i) => {
    if (i + 1 >= text.length) return text.slice(i);
    if (text.charCodeAt(i) < 0x80 && text.charCodeAt(i + 1) < 0x80 && text.charCodeAt(i) !== 13) return text[i];
    const re = /\r\n|(?:\p{RI}\p{RI}|[\u1100-\u115F]+[\u1160-\u11A7]*[\u11A8-\u11FF]*|[\uAC00-\uD7A3][\u1160-\u11FF]*|[^])(?:\u200D\p{ExtPict}|[\p{M}\u200C\u200D\p{EMod}\u{E0020}-\u{E007F}])*/uy;
    re.lastIndex = i;
    return re.exec(text)[0];
  };

  // getSelection(): what the user selected of the page's text, or a script did (which is then
  // selected on the page too, where there's text in it).
  if (typeof global.getSelection !== 'function') {
    // Each document's: { doc; at: [anchor, offset, focus, offset]; range: a Range of that, once
    // asked for; seen: what the browser had when `at` was last its own, or told to it }.
    const states = new WeakMap(), selections = new WeakMap();
    const same = (p, q) => p === q || !!p && !!q && p[0] === q[0] && p[1] === q[1] && p[2] === q[2] && p[3] === q[3];
    const now = (sel) => {
      const st = states.get(sel), q = pageSelection(st.doc);
      if (q !== undefined && !same(q, st.seen)) { st.seen = q; st.at = q && q.slice(0, 4); st.range = null; }
      return st.at;
    };
    const ordered = (p) => (comparePlaces(p[0], p[1], p[2], p[3]) > 0 ? [p[2], p[3], p[0], p[1]] : p);
    const rangeOf = (p) => { const r = document.createRange(), [a, ao, b, bo] = ordered(p); r.setStart(a, ao); r.setEnd(b, bo); return r; };
    // A caret is shown in what's editable only: its place in the text there (none: null).
    const caretAt = (node, offset) => {
      if (!(node.nodeType === 1 ? node : node.parentElement)?.isContentEditable) return null;
      if (node.nodeType === 3) return [node, offset];
      const end = (n, last) => { while (n && n.nodeType === 1 && n.nodeName !== 'BR') n = last ? n.lastChild : n.firstChild; return n && (n.nodeType === 3 || !last) ? n : null; };
      const after = end(node.childNodes[offset], false), before = end(node.childNodes[offset - 1], true);
      return before && node.childNodes[offset - 1] === before ? [before, before.data.length] : after ? [after, 0] : before ? [before, before.data.length] : null;
    };
    const set = (sel, p, own = null) => {
      const st = states.get(sel), doc = st.doc;
      if (p) {
        for (const i of [0, 2]) {
          p[i + 1] >>>= 0;
          if (p[i + 1] > lengthOf(p[i])) throw new DOMException('The offset ' + p[i + 1] + " is larger than the node's length.", 'IndexSizeError');
        }
        if (!doc.contains(p[0]) || !doc.contains(p[2])) return;
      }
      st.at = p;
      st.range = own;
      if (p) picked = null;
      const texts = p ? rangeTexts(rangeOf(p)) : [];
      if (texts.length) {
        const [a, from] = texts[0], [b, , to] = texts[texts.length - 1];
        if (comparePlaces(p[0], p[1], p[2], p[3]) > 0) selectPage(doc, b, to, a, from); else selectPage(doc, a, from, b, to);
      } else {
        const c = p && p[0] === p[2] && p[1] === p[3] ? caretAt(p[0], p[1]) : null;
        if (c) selectPage(doc, ...c, ...c); else selectPage(doc);
      }
      st.seen = pageSelection(doc) ?? null;
    };
    class Selection {
      constructor(key, doc) {
        if (key !== states) throw new TypeError('Illegal constructor');
        states.set(this, { doc, at: null, range: null, seen: null });
      }
      get rangeCount() { return now(this) ? 1 : 0; }
      get isCollapsed() { const p = now(this); return !p || p[0] === p[2] && p[1] === p[3]; }
      get type() { return !now(this) ? 'None' : this.isCollapsed ? 'Caret' : 'Range'; }
      get anchorNode() { return now(this)?.[0] ?? null; }
      get anchorOffset() { return now(this)?.[1] ?? 0; }
      get focusNode() { return now(this)?.[2] ?? null; }
      get focusOffset() { return now(this)?.[3] ?? 0; }
      get direction() { const p = now(this), c = p ? comparePlaces(p[0], p[1], p[2], p[3]) : 0; return c < 0 ? 'forward' : c > 0 ? 'backward' : 'none'; }
      getRangeAt(i) {
        const p = now(this);
        if (!p || i >>> 0 !== 0) throw new DOMException('no range at ' + i, 'IndexSizeError');
        const st = states.get(this);
        return st.range || (st.range = rangeOf(p));
      }
      addRange(r) { if (!now(this)) set(this, [r.startContainer, r.startOffset, r.endContainer, r.endOffset], r); }
      removeRange(r) { if (now(this) && states.get(this).range === r) set(this, null); else throw new DOMException("The range isn't the selection's.", 'NotFoundError'); }
      removeAllRanges() { now(this); set(this, null); }
      empty() { this.removeAllRanges(); }
      collapse(node, offset = 0) { now(this); set(this, node ? [node, offset, node, offset] : null); }
      setPosition(node, offset) { this.collapse(node, offset); }
      collapseToStart() { this._end(0); }
      collapseToEnd() { this._end(2); }
      _end(i) {
        const p = now(this);
        if (!p) throw new DOMException('Nothing is selected.', 'InvalidStateError');
        const o = ordered(p);
        set(this, [o[i], o[i + 1], o[i], o[i + 1]]);
      }
      extend(node, offset = 0) {
        const p = now(this);
        if (!p) throw new DOMException('Nothing is selected.', 'InvalidStateError');
        set(this, [p[0], p[1], node, offset]);
      }
      selectAllChildren(node) { now(this); set(this, [node, 0, node, node.childNodes.length]); }
      setBaseAndExtent(a, ao, f, fo) { now(this); set(this, [a, ao, f, fo]); }
      deleteFromDocument() { const p = now(this); if (p && !this.isCollapsed) { const r = rangeOf(p); r.deleteContents(); set(this, [r.startContainer, r.startOffset, r.startContainer, r.startOffset]); } }
      // The caret, or the selection's moving end, on by a character, a word, or to an end
      // (of the line, the block, all of it). An editor asks for the character before the
      // caret so, to delete it. ("line", up and down: not here.)
      modify(alter, direction, unit) {
        const p = now(this), extend = String(alter).toLowerCase() === 'extend', way = String(direction).toLowerCase();
        unit = String(unit).toLowerCase();
        if (!p || !extend && String(alter).toLowerCase() !== 'move' || !['forward', 'backward', 'left', 'right'].includes(way)) return;
        if (!['character', 'word', 'lineboundary', 'paragraphboundary', 'sentenceboundary', 'documentboundary'].includes(unit)) return;
        const forward = way === 'forward' || way === 'right';
        if (!extend && unit === 'character' && !this.isCollapsed) { this._end(forward ? 2 : 0); return; }
        const doc = states.get(this).doc, block = (n) => { let e = n.parentElement; while (e && e.parentElement && /^(inline|contents)/.test(getComputedStyle(e).display)) e = e.parentElement; return e; };
        // The texts it moves through: the editable part it's in, or the page's.
        let root = p[2].nodeType === 1 ? p[2] : p[2].parentElement;
        if (root?.isContentEditable) while (root.parentElement?.isContentEditable) root = root.parentElement;
        else root = doc.body;
        if (!root) return;
        const texts = [], walk = doc.createTreeWalker(root, 4);
        for (let n; (n = walk.nextNode());) if (n.data && (/[^ \t\r\n]/.test(n.data) || !/[\r\n]/.test(n.data)) && n.parentElement.getClientRects().length) texts.push(n);
        if (!texts.length) return;
        let i = texts.indexOf(p[2]), at = p[3];
        if (i < 0) {
          i = texts.findIndex((t) => comparePlaces(t, 0, p[2], p[3]) >= 0);
          if (i < 0) { i = texts.length - 1; at = texts[i].data.length; }
          else if (!forward && i > 0) at = texts[--i].data.length;
          else at = 0;
        }
        const together = (a, b) => { // (no line between them)
          if (block(a) !== block(b)) return false;
          const r = doc.createRange();
          r.setStart(a, a.data.length); r.setEnd(b, 0);
          return !r.cloneContents().querySelector('br');
        };
        // One on, or false at an end of all of it; 'line' where that was only onto the next line.
        const step = () => {
          const text = texts[i].data;
          if (forward) {
            if (at < text.length) { at += graphemeAt(text, at).length; return true; }
            if (i + 1 >= texts.length) return false;
            const joined = together(texts[i], texts[i + 1]);
            ++i; at = 0;
            return joined ? step() : 'line';
          }
          if (at > 0) {
            // (Read from a little before: where one begins can't be told from its end.)
            let from = Math.max(0, at - 40), last = from;
            if (from && /[\uDC00-\uDFFF]/.test(text[from])) last = --from;
            while (from < at) { last = from; from += graphemeAt(text, from).length; }
            at = last;
            return true;
          }
          if (i === 0) return false;
          const joined = together(texts[i - 1], texts[i]);
          --i; at = texts[i].data.length;
          return joined ? step() : 'line';
        };
        const passed = (a, b) => { const text = texts[i].data; return forward ? text.slice(b, at) : text.slice(at, a); };
        if (unit === 'character') step();
        else if (unit === 'word') {
          // The spaces and signs first, then the word.
          for (let inWord = false;;) {
            const was = [i, at], how = step();
            if (!how) break;
            if (how === 'line') { if (inWord) [i, at] = was; if (inWord) break; continue; }
            const char = passed(was[0] === i ? was[1] : texts[i].data.length, was[0] === i ? was[1] : 0);
            const word = /[\p{L}\p{N}\p{M}_]/u.test(char);
            if (inWord && !word) { [i, at] = was; break; }
            inWord ||= word;
          }
        } else if (unit === 'documentboundary') { i = forward ? texts.length - 1 : 0; at = forward ? texts[i].data.length : 0; }
        else {
          const top = () => { const r = doc.createRange(), n = texts[i].data.length; r.setStart(texts[i], Math.max(0, Math.min(at, n - 1))); r.setEnd(texts[i], Math.min(n, Math.max(at, 0) + (at < n ? 1 : 0))); const b = r.getClientRects(); return b.length ? b[0].bottom : null; };
          const line = unit === 'lineboundary' ? top() : null;
          for (let k = 0; k < 20000; ++k) {
            const was = [i, at], how = step();
            if (!how) break;
            const here = line === null ? null : top();
            if (how === 'line' || here !== null && Math.abs(here - line) > 4) { [i, at] = was; break; }
          }
        }
        set(this, extend ? [p[0], p[1], texts[i], at] : [texts[i], at, texts[i], at]);
      }
      containsNode(node, partly = false) {
        const p = now(this);
        if (!p || !node.parentNode) return false;
        const [a, ao, b, bo] = ordered(p), up = node.parentNode, i = Array.prototype.indexOf.call(up.childNodes, node);
        return partly ? comparePlaces(up, i + 1, a, ao) > 0 && comparePlaces(up, i, b, bo) < 0 : comparePlaces(up, i, a, ao) >= 0 && comparePlaces(up, i + 1, b, bo) <= 0;
      }
      toString() {
        const p = now(this), q = pageSelection(states.get(this).doc);
        return q ? q[4] : q === undefined && p ? rangeOf(p).toString() : '';
      }
    }
    for (const name of ['_end']) Object.defineProperty(Selection.prototype, name, { enumerable: false });
    const selectionOf = (doc) => {
      let sel = selections.get(doc);
      if (!sel) selections.set(doc, sel = new Selection(states, doc));
      return sel;
    };

    // Writing in an editable box: __xwebEdit(host, inputType, data) does what's typed in it to its
    // nodes and says whether it did; the engine tells the page's scripts before and after.
    {
      const BLOCKS = new Set('ADDRESS ARTICLE ASIDE BLOCKQUOTE BODY CENTER DD DETAILS DIV DL DT FIELDSET FIGCAPTION FIGURE FOOTER FORM H1 H2 H3 H4 H5 H6 HEADER LI MAIN NAV OL P PRE SECTION TABLE TBODY TD TFOOT TH THEAD TR UL'.split(' '));
      const NB = '\u00a0';
      const block = (n) => n.nodeType === 1 && BLOCKS.has(n.nodeName);
      const index = (n) => Array.prototype.indexOf.call(n.parentNode.childNodes, n);
      const blockIn = (host, n) => { while (n !== host && !block(n)) n = n.parentNode; return n; };
      const keeps = (n) => /^(pre|break-spaces)/.test(getComputedStyle(n.nodeType === 1 ? n : n.parentElement).whiteSpace);
      // Spaces in the source between blocks, which aren't text.
      const between = (n) => n.nodeType === 3 && !/[^ \t\r\n\f]/.test(n.data) && !keeps(n) &&
        (!n.previousSibling || block(n.previousSibling)) && (!n.nextSibling || block(n.nextSibling)) && !!(n.previousSibling || n.nextSibling || block(n.parentNode));
      const atom = (n) => n.nodeType === 1 && /^(BR|IMG|HR|INPUT|BUTTON|SELECT|TEXTAREA|VIDEO|AUDIO|CANVAS|IFRAME|OBJECT|EMBED)$/i.test(n.nodeName) ||
        n.nodeType === 1 && (n.getAttribute('contenteditable') || '').toLowerCase() === 'false';
      // The next thing in it after (or before) `n`, not in it: text, or what's one thing to a caret.
      const leaf = (host, n, back) => {
        const down = (m) => {
          for (;;) {
            if (m.nodeType === 3 || m.nodeType !== 1 || atom(m)) return m;
            const c = back ? m.lastChild : m.firstChild;
            if (!c) return m;
            m = c;
          }
        };
        for (;;) {
          while (n !== host && !(back ? n.previousSibling : n.nextSibling)) n = n.parentNode;
          if (n === host) return null;
          n = down(back ? n.previousSibling : n.nextSibling);
          if (n.nodeType === 3 ? n.data && !between(n) : n.nodeType === 1 && atom(n)) return n;
        }
      };
      const empty = (b) => { for (const c of b.childNodes) if (c.nodeType === 1 ? atom(c) || !empty(c) : c.nodeType === 3 && c.data && !between(c)) return false; return true; };
      // Nothing in it, or only the break that holds a blank line open.
      const blank = (b) => { const br = leaf(b, b.insertBefore(document.createTextNode(''), b.firstChild), false); b.firstChild.remove(); return !br || br.nodeName === 'BR' && !leaf(b, br, false); };
      const fill = (b) => { if (b.isConnected && empty(b)) { while (b.firstChild && b.firstChild.nodeType !== 1) b.firstChild.remove(); let at = b; while (at.firstChild && at.firstChild.nodeType === 1) at = at.firstChild; at.appendChild(document.createElement('br')); } };
      // Spaces touching `at` in a text, so that all of them show: no two plain ones together, nor one at an end.
      const spaces = (t, from, to) => {
        const s = t.data, is = (c) => c === ' ' || c === NB;
        if (keeps(t)) return;
        let a = from, z = to;
        while (a > 0 && is(s[a - 1])) --a;
        while (z < s.length && is(s[z])) ++z;
        let out = '';
        for (let i = a; i < z; ++i) out += !is(s[i]) ? s[i] : i === 0 || i === s.length - 1 || out.endsWith(' ') || (i === a && a > 0 && s[a - 1] === ' ') ? NB : ' ';
        if (out !== s.slice(a, z)) t.data = s.slice(0, a) + out + s.slice(z);
      };
      // What's from one place to another goes, and the blocks at its ends are one.
      const cut = (host, p) => {
        const r = rangeOf(p), first = blockIn(host, r.startContainer), last = blockIn(host, r.endContainer);
        let n = r.startContainer, o = r.startOffset;
        r.deleteContents();                        // (where it began is still there: only what's after that is gone)
        if (first === last && n.nodeType === 3) spaces(n, o, o);   // (up to another text too: a word partly bold)
        if (first !== last && last.isConnected) {
          if (!last.contains(first) && blank(last)) last.replaceChildren();
          const mark = document.createTextNode('');
          if (n.nodeType === 3) n.parentNode.insertBefore(mark, n.nextSibling); else n.insertBefore(mark, n.childNodes[o] || null);
          let into = mark;
          const put = (c) => { into.parentNode.insertBefore(c, into.nextSibling); into = c; };
          if (last.contains(first)) {              // (up to text beside the block: that line's of it)
            let top = first;
            while (top.parentNode !== last) top = top.parentNode;
            while (into.parentNode !== first) into = into.parentNode;
            for (let c; (c = top.nextSibling) && !block(c);) put(c);
          } else {
            while (into !== first && into.parentNode !== first && !first.contains(last)) into = into.parentNode;
            for (let c = last.firstChild; c && !block(c); c = last.firstChild) put(c);
            for (let b = last; b !== host && b !== first && !b.contains(mark) && empty(b);) { const up = b.parentNode; b.remove(); b = up; }
          }
          if (n.nodeType !== 3) { n = mark.parentNode; o = index(mark); }
          mark.remove();
        }
        const b = blockIn(host, n);
        // (An inline that's all gone goes too.)
        while (n !== b && (n.nodeType === 3 ? !n.data : !n.firstChild)) { const up = n.parentNode; o = index(n); n.remove(); n = up; }
        // (And the text before it ends there now.)
        const left = first === last && n.nodeType !== 3 ? n.childNodes[o - 1] : null;
        if (left && left.nodeType === 3 && /[^ \t\r\n\f]/.test(left.data)) spaces(left, left.data.length, left.data.length);
        if (empty(b)) { fill(b); let br = b; while (br.firstChild) br = br.firstChild; return [br.parentNode, 0]; }
        if (n === b) {                             // (a line beside blocks, emptied: it's still a line)
          let prev = n.childNodes[o - 1], next = n.childNodes[o];
          while (prev && between(prev)) prev = prev.previousSibling;
          while (next && between(next)) next = next.nextSibling;
          if ((!prev || block(prev) || prev.nodeName === 'BR') && (!next || block(next))) n.insertBefore(document.createElement('br'), n.childNodes[o] || null);
        }
        return [n, o];
      };
      const write = (host, [n, o], text) => {
        if (n.nodeType !== 3) {
          const after = n.childNodes[o], before = n.childNodes[o - 1];
          if (before && before.nodeType === 3 && !between(before)) { n = before; o = before.data.length; }
          else if (after && after.nodeType === 3 && !between(after)) { n = after; o = 0; }
          else {
            const t = document.createTextNode(''), b = blockIn(host, n);
            n.insertBefore(t, after || null);
            if (after && after.nodeName === 'BR' && !leaf(b, after, false) && !leaf(b, t, true)) after.remove();   // (it held the blank line)
            n = t;
            o = 0;
          }
        }
        n.data = n.data.slice(0, o) + text + n.data.slice(o);
        spaces(n, o, o + text.length);
        return [n, o + text.length];
      };
      const lineBreak = (host, [n, o]) => {
        const br = document.createElement('br');
        if (n.nodeType === 3) {
          const rest = n.cloneNode(false);
          rest.data = n.data.slice(o);
          n.data = n.data.slice(0, o);
          n.parentNode.insertBefore(br, n.nextSibling);
          if (rest.data) { br.parentNode.insertBefore(rest, br.nextSibling); spaces(rest, 0, 0); }
          spaces(n, o, o);
          if (!n.data) n.remove();
        } else {
          n.insertBefore(br, n.childNodes[o] || null);
        }
        const next = leaf(blockIn(host, br), br, false);
        if (!next || blockIn(host, next) !== blockIn(host, br)) br.parentNode.insertBefore(document.createElement('br'), br.nextSibling);
        const t = br.nextSibling;
        return t && t.nodeType === 3 ? [t, 0] : [br.parentNode, index(br) + 1];
      };
      const paragraph = (host, [n, o]) => {
        let b = blockIn(host, n);
        if (/^(TD|TH|TABLE|TR|TBODY|PRE)$/.test(b.nodeName)) return lineBreak(host, [n, o]);
        if (b.nodeName === 'LI' && blank(b)) {      // (Enter on an empty item: out of the list)
          const list = b.parentNode, rest = list.cloneNode(false), line = document.createElement('div');
          while (b.nextSibling) rest.appendChild(b.nextSibling);
          list.parentNode.insertBefore(line, list.nextSibling);
          if (rest.querySelector('li')) list.parentNode.insertBefore(rest, line.nextSibling);
          b.remove();
          if (!list.querySelector('li')) list.remove();
          fill(line);
          return [line, 0];
        }
        // From the caret to the end of its line, into a block after it.
        let right = null;
        if (n.nodeType === 3) {
          right = n.cloneNode(false);
          right.data = n.data.slice(o);
          n.data = n.data.slice(0, o);
          spaces(n, o, o);
        }
        let at = n, next = n.nodeType === 3 ? n.nextSibling : n.childNodes[o] || null;
        if (n.nodeType === 3) at = n.parentNode;
        const some = () => !!right && (right.nodeType !== 3 || !!right.data);
        while (at !== b) {
          const c = at.cloneNode(false);
          c.removeAttribute('id');
          if (some()) c.appendChild(right);
          while (next) { const m = next; next = next.nextSibling; c.appendChild(m); }
          right = c;
          next = at.nextSibling;
          at = at.parentNode;
        }
        const heading = /^H[1-6]$/.test(b.nodeName);
        const fresh = b === host || heading && !next && !(some() && right.textContent) ? document.createElement('div') : b.cloneNode(false);
        fresh.removeAttribute('id');
        if (some()) fresh.appendChild(right);
        const stop = next;
        for (let m = next; m && !(b === host && block(m));) { const c = m; m = m.nextSibling; fresh.appendChild(c); }
        if (b === host) {
          let before = stop && stop.parentNode === host ? stop : null;
          if (!before) { let up = n; while (up.parentNode !== host && up !== host) up = up.parentNode; before = up === host ? host.childNodes[o] || null : up.nextSibling; }
          host.insertBefore(fresh, before);
          if (!fresh.previousSibling || block(fresh.previousSibling) && !leaf(host, fresh, true)) { const line = document.createElement('div'); host.insertBefore(line, fresh); fill(line); }
        } else {
          b.parentNode.insertBefore(fresh, b.nextSibling);
          fill(b);
        }
        fill(fresh);
        let first = fresh;
        while (first.firstChild && first.firstChild.nodeType === 1 && !atom(first.firstChild)) first = first.firstChild;
        if (first.firstChild && first.firstChild.nodeType === 3) { first = first.firstChild; spaces(first, 0, 0); }
        return [first, 0];
      };
      // The place a character (or a line's end) before or after one: null at the box's.
      const beside = (host, [n, o], back) => {
        if (n.nodeType !== 3) {
          const c = back ? n.childNodes[o - 1] : n.childNodes[o];
          const mark = c || n;
          if (c && c.nodeType === 3 && !between(c) && c.data) return beside(host, [c, back ? c.data.length : 0], back);
          if (c && atom(c) && !(c.nodeName === 'BR' && !back)) return [n, back ? o - 1 : o + 1];
          if (c && c.nodeType === 1 && !atom(c)) {
            const inside = document.createTextNode('');
            n.insertBefore(inside, back ? c.nextSibling : c);
            const l = leaf(host, inside, back);
            inside.remove();
            return l ? ends(host, l, blockIn(host, n), back) : null;
          }
          if (c === undefined && n === host) return null;
          const l = leaf(host, mark, back);
          return l ? ends(host, l, blockIn(host, n), back) : null;
        }
        const s = n.data;
        const whole = back ? s.slice(0, o) : s.slice(o);
        if (whole && !(!keeps(n) && !/[^ \t\r\n\f]/.test(whole) && blockIn(host, n) !== blockIn(host, leaf(host, n, back) || host) && whole.length > 0 && /[\r\n\t]/.test(whole))) {
          const parts = typeof Intl === 'object' && Intl.Segmenter ? Array.from(new Intl.Segmenter().segment(back ? whole.slice(-32) : whole.slice(0, 32)), (x) => x.segment) : Array.from(whole);
          const len = parts.length ? (back ? parts[parts.length - 1] : parts[0]).length : 1;
          return [n, back ? o - len : o + len];
        }
        const l = leaf(host, n, back);
        return l ? ends(host, l, blockIn(host, n), back) : null;
      };
      const ends = (host, l, from, back) => {
        const same = blockIn(host, l) === from;
        if (l.nodeType === 3) return same ? beside(host, [l, back ? l.data.length : 0], back) : [l, back ? l.data.length : 0];
        const i = index(l);
        if (l.nodeName === 'BR' && !same) return [l.parentNode, i];       // (a blank line: that's its place)
        return same ? [l.parentNode, back ? i : i + 1] : [l.parentNode, back ? i + 1 : i];
      };

      // How text is marked (the buttons of an editor's bar): the elements that say so, and whether
      // a text's shown so by them or by the page's styles.
      const styled = (t) => getComputedStyle(t.nodeType === 1 ? t : t.parentElement);
      const MARKS = {
        bold: { tag: 'b', are: /^(B|STRONG)$/, is: (t) => { const w = styled(t).fontWeight; return w ? w === 'bold' || Number(w) >= 600 : null; }, not: 'font-weight:normal' },
        italic: { tag: 'i', are: /^(I|EM)$/, is: (t) => { const w = styled(t).fontStyle; return w ? /^(italic|oblique)/.test(w) : null; }, not: 'font-style:normal' },
        underline: { tag: 'u', are: /^(U|INS)$/ }, strikethrough: { tag: 'strike', are: /^(S|STRIKE|DEL)$/ },
        subscript: { tag: 'sub', are: /^SUB$/ }, superscript: { tag: 'sup', are: /^SUP$/ },
        createlink: { tag: 'a', are: /^A$/ },
      };
      const COLOURS = { forecolor: 'color', backcolor: 'background-color', hilitecolor: 'background-color', fontname: 'font-family', fontsize: 'font-size' };
      const holder = (host, t, are) => { for (let n = t.parentNode; n && n !== host; n = n.parentNode) if (are.test(n.nodeName)) return n; return null; };
      const marked = (host, t, m) => (m.is ? m.is(t) : null) ?? !!holder(host, t, m.are);   // (no style to ask: by the element)
      const textsIn = (host, p) => rangeTexts(rangeOf(p)).filter(([t]) => host.contains(t) && !between(t) && t.parentElement.isContentEditable);
      // The part of a text by itself, so it can be marked.
      const part = ([t, from, to]) => {
        const cutAt = (n, o) => { const rest = n.cloneNode(false); rest.data = n.data.slice(o); n.data = n.data.slice(0, o); n.parentNode.insertBefore(rest, n.nextSibling); return rest; };
        if (to < t.data.length) cutAt(t, to);
        return from > 0 ? cutAt(t, from) : t;
      };
      // Out of an element it's in, which stays round what's before and after it.
      const out = (n, from) => {
        for (;;) {
          const up = n.parentNode, last = up === from;
          const before = up.cloneNode(false), after = up.cloneNode(false);
          while (n.previousSibling) before.insertBefore(n.previousSibling, before.firstChild);
          while (n.nextSibling) after.appendChild(n.nextSibling);
          if (before.firstChild) up.parentNode.insertBefore(before, up);
          if (after.firstChild) up.parentNode.insertBefore(after, up.nextSibling);
          if (last) { up.parentNode.replaceChild(n, up); return n; }
          n = up;
        }
      };
      const wrap = (t, el) => {
        t.parentNode.insertBefore(el, t);
        el.appendChild(t);
        const b = el.previousSibling;                // (beside one just like it: one)
        if (b && b.nodeType === 1 && b.nodeName === el.nodeName && b.cloneNode(false).outerHTML === el.cloneNode(false).outerHTML) { while (el.firstChild) b.appendChild(el.firstChild); el.remove(); }
      };
      // Marks what's from one place to another, or takes the mark off: the places it's at then.
      const mark = (host, p, name, on, value) => {
        const m = MARKS[name], pieces = textsIn(host, p);
        let first = null, last = null;
        for (const piece of pieces) {
          let t = part(piece);
          if (m) {
            for (let h; (!on || name === 'createlink') && (h = holder(host, t, m.are));) { let top = t; while (top.parentNode !== h) top = top.parentNode; out(t, h); }
            if (on && !marked(host, t, m)) { const el = document.createElement(m.tag); if (name === 'createlink') el.setAttribute('href', value); wrap(t, el); }
            else if (!on && m.not && m.is(t)) { const el = document.createElement('span'); el.setAttribute('style', m.not); wrap(t, el); }
          } else {
            const tag = name === 'fontsize' ? 'font' : 'span', up = t.parentNode;
            const own = up !== host && up.localName === tag && up.childNodes.length === 1, el = own ? up : document.createElement(tag);   // (its own already: that one)
            if (tag === 'font') el.setAttribute('size', value); else el.style.setProperty(COLOURS[name], value);
            if (!own && el.attributes.length && el.getAttribute('style') !== '') wrap(t, el);
          }
          first = first || t;
          last = t;
        }
        return first ? [first, 0, last, last.data.length] : p;
      };
      // The blocks a selection's in, the innermost; what stands in the box by itself has one put round it.
      const blocksIn = (host, p) => {
        const found = [], add = (n) => {
          let b = n === host ? host : blockIn(host, n);
          if (b === host) {
            while (n !== host && n.parentNode !== host) n = n.parentNode;
            if (n === host) n = host.childNodes[p[1]] || host.lastChild;
            const line = document.createElement('div');
            if (!n) { host.appendChild(line); fill(line); }
            else if (block(n)) return void found.push(n);
            else {
              while (n.previousSibling && !block(n.previousSibling) && n.previousSibling.nodeName !== 'BR') n = n.previousSibling;
              host.insertBefore(line, n);
              for (let c; (c = line.nextSibling) && !block(c);) { line.appendChild(c); if (c.nodeName === 'BR') { if (line.childNodes.length > 1) c.remove(); break; } }
            }
            b = line;
          }
          if (!found.includes(b)) found.push(b);
        };
        const texts = p[0] === p[2] && p[1] === p[3] ? [] : textsIn(host, p);
        if (!texts.length) add(p[0]); else for (const [t] of texts) add(t);
        return found;
      };
      const itemOf = (host, b) => { for (let n = b; n !== host; n = n.parentNode) if (n.nodeName === 'LI') return n; return null; };
      const renamed = (b, tag) => { const c = document.createElement(tag); for (const a of b.attributes) if (a.name !== 'id') c.setAttribute(a.name, a.value); while (b.firstChild) c.appendChild(b.firstChild); b.replaceWith(c); return c; };
      const listed = (host, p, tag) => {
        const blocks = blocksIn(host, p), items = blocks.map((b) => itemOf(host, b)), T = tag.toUpperCase();
        if (items.every((li) => li && li.parentNode.nodeName === T)) {
          for (const li of new Set(items)) { let n = li; const list = li.parentNode; out(n, list); renamed(li, 'div'); }
          return;
        }
        for (const [i, b] of blocks.entries()) {
          if (items[i]) { if (items[i].isConnected && items[i].parentNode.nodeName !== T) renamed(items[i].parentNode, tag); continue; }
          const list = document.createElement(tag), li = document.createElement('li'), keep = /^(TD|TH)$/.test(b.nodeName);
          if (keep) { while (b.firstChild) li.appendChild(b.firstChild); b.appendChild(list); }
          else { b.replaceWith(list); while (b.firstChild) li.appendChild(b.firstChild); }
          list.appendChild(li);
          const before = list.previousSibling;
          if (before && before.nodeName === T) { while (list.firstChild) before.appendChild(list.firstChild); list.remove(); }
        }
      };

      // Further in, or further out: an item into the list of the one before it, a block into a quote's margin.
      const LISTS = /^(UL|OL)$/;
      const indented = (host, p) => {
        const blocks = blocksIn(host, p), seen = new Set();
        for (const b of blocks) {
          const li = itemOf(host, b);
          if (li) {
            if (seen.has(li) || [...seen].some((s) => s.contains(li))) continue;
            seen.add(li);
            const list = li.parentNode, before = li.previousElementSibling;
            if (!before) continue;
            let into = LISTS.test(before.nodeName) ? before : before.lastElementChild;
            if (!into || !LISTS.test(into.nodeName)) { into = document.createElement(list.localName); before.appendChild(into); }
            into.appendChild(li);
            continue;
          }
          const inner = /^(TD|TH)$/.test(b.nodeName), was = b.previousSibling;
          if (!inner && was && seen.has(was)) { was.appendChild(b); continue; }
          const quote = document.createElement('blockquote');
          quote.setAttribute('style', 'margin: 0 0 0 40px; border: none; padding: 0px;');
          if (inner) { while (b.firstChild) quote.appendChild(b.firstChild); b.appendChild(quote); }
          else { b.replaceWith(quote); quote.appendChild(b); }
          seen.add(quote);
        }
      };
      const outdented = (host, p) => {
        let q = p, any = false;
        const plainly = (b) => { const c = renamed(b, 'div'); c.removeAttribute('style'); q = q.map((n) => (n === b ? c : n)); };
        const seen = new Set();
        for (const b of blocksIn(host, p)) {
          const li = itemOf(host, b);
          if (li) {
            if (seen.has(li)) continue;
            seen.add(li);
            const list = li.parentNode, up = list.parentNode;
            if (up.nodeName === 'LI') {
              if (li.nextSibling) {                  // (those after it stay as far in: under it now)
                const rest = list.cloneNode(false);
                while (li.nextSibling) rest.appendChild(li.nextSibling);
                if (rest.querySelector('li')) li.appendChild(rest);
              }
              up.parentNode.insertBefore(li, up.nextSibling);
              if (!list.querySelector('li')) list.remove();
            } else {
              out(li, list);
              if (!LISTS.test(up.nodeName)) plainly(li);
            }
            any = true;
            continue;
          }
          let quote = b;
          while (quote !== host && quote.nodeName !== 'BLOCKQUOTE') quote = quote.parentNode;
          if (quote === host) continue;
          if (quote === b) plainly(b); else out(b, quote);
          any = true;
        }
        return any ? q : null;
      };

      // What's copied from a page with how it looks, and what may be pasted of such: only elements
      // and attributes known here. Nothing that runs, or takes anything from the page it's put in.
      const KEPT = /^(A|B|STRONG|I|EM|U|INS|S|STRIKE|DEL|SUB|SUP|CODE|BR|HR|IMG|SPAN|FONT|CENTER|P|DIV|H[1-6]|UL|OL|LI|DL|DT|DD|BLOCKQUOTE|PRE|TABLE|CAPTION|THEAD|TBODY|TFOOT|TR|TD|TH)$/;
      const LEFT = /^(SCRIPT|STYLE|NOSCRIPT|TEMPLATE|HEAD|TITLE|META|LINK|BASE|IFRAME|OBJECT|EMBED|INPUT|BUTTON|SELECT|TEXTAREA|CANVAS|VIDEO|AUDIO|SVG|MATH)$/i;
      const SAID = ['alt', 'title', 'width', 'height', 'colspan', 'rowspan', 'color', 'size', 'face', 'align', 'dir', 'lang', 'start', 'type'];
      const LOOKS = ['color', 'background-color', 'font-size', 'font-family', 'font-weight', 'font-style', 'text-align', 'text-decoration', 'text-decoration-line'];
      const address = (v, base, picture) => { try { const u = new URL(v, base).href; return (picture ? /^(https?:|data:image\/)/i : /^(https?|mailto|tel):/i).test(u) ? u : ''; } catch (e) { return ''; } };
      const under = (n, are) => { for (; n; n = n.parentNode) if (are.test(n.nodeName)) return true; return false; };
      // `n` (what's in the range of it, if there's one: then it's on a page, and shown somehow) into `into`.
      // (user-select: none: a listing's line numbers aren't copied with it.)
      const unpicked = (el) => !!el && el.nodeType === 1 && getComputedStyle(el).userSelect === 'none' && !el.isContentEditable;
      const carry = (n, into, r) => {
        if (r && !r.intersectsNode(n)) return;
        if (r && (n.nodeType === 3 ? unpicked(n.parentNode) : n.nodeName === 'IMG' && unpicked(n))) return;
        if (n.nodeType === 3) {
          const s = n.data.slice(r && n === r.startContainer ? r.startOffset : 0, r && n === r.endContainer ? r.endOffset : undefined);
          if (!s || between(n)) return;
          if (r) {
            if (!under(into, /^(B|STRONG|H[1-6]|TH)$/) && MARKS.bold.is(n)) into = into.appendChild(document.createElement('b'));
            if (!under(into, /^(I|EM)$/) && MARKS.italic.is(n)) into = into.appendChild(document.createElement('i'));
          }
          if (!r || !keeps(n) || under(into, /^PRE$/)) return void into.appendChild(document.createTextNode(s));
          s.split('\n').forEach((line, i) => {
            if (i) into.appendChild(document.createElement('br'));
            if (line) into.appendChild(document.createTextNode(line.replace(/ (?= )|^ | $/g, NB)));
          });
          return;
        }
        if (n.nodeType !== 1 || LEFT.test(n.nodeName)) return;
        const display = r ? getComputedStyle(n).display : '';
        if (display === 'none') return;
        const wide = /^(block|flex|grid|flow-root)/.test(display);
        const tag = KEPT.test(n.nodeName) ? (n.nodeName === 'SPAN' && wide ? 'div' : n.localName) : block(n) || wide ? 'div' : 'span';
        const el = document.createElement(tag);
        for (const a of SAID) if (n.hasAttribute(a)) el.setAttribute(a, n.getAttribute(a));
        for (const [a, are] of [['href', 'a'], ['src', 'img']]) {
          const to = tag === are && n.hasAttribute(a) ? address(n.getAttribute(a), n.baseURI, a === 'src') : '';
          if (to) el.setAttribute(a, to);
        }
        if (tag === 'img' && !el.hasAttribute('src')) return;
        for (const name of LOOKS) { const v = n.hasAttribute('style') ? n.style.getPropertyValue(name) : ''; if (v && !/[(\\]/.test(v.replace(/\b(rgb|hsl)a?\(/gi, ''))) el.style.setProperty(name, v); }
        for (const c of Array.from(n.childNodes)) carry(c, el, r);
        if (/^(br|hr|img)$/.test(tag)) { into.appendChild(el); return; }
        if (!el.firstChild && !/^(td|th)$/.test(tag)) return;
        if (/^(span|font|a)$/.test(tag) && !el.attributes.length) while (el.firstChild) into.appendChild(el.firstChild); else into.appendChild(el);
      };
      const copied = (doc) => {
        const p = now(selectionOf(doc));
        if (!p || p[0] === p[2] && p[1] === p[3]) return '';
        const r = rangeOf(ordered(p)), box = document.createElement('div');
        let top = r.commonAncestorContainer;
        while (top.parentNode && top.nodeType !== 9 && !(top.nodeType === 1 && block(top))) top = top.parentNode;
        if (/^(TR|THEAD|TBODY|TFOOT)$/.test(top.nodeName)) while (top.parentNode && top.nodeName !== 'TABLE') top = top.parentNode;
        if (/^(UL|OL|DL|TABLE)$/.test(top.nodeName)) carry(top, box, r); else for (const c of Array.from(top.childNodes)) carry(c, box, r);
        return box.innerHTML;
      };
      const cleaned = (html) => {
        const box = document.createElement('div');
        for (const c of Array.from(new DOMParser().parseFromString(html, 'text/html').body.childNodes)) carry(c, box, null);
        return box.innerHTML;
      };
      // A piece's paragraphs, put where text is: the first goes on with the line, and the line's rest with the last.
      const simple = (n) => !!n && /^(P|DIV)$/.test(n.nodeName) && !Array.from(n.childNodes).some(block);
      const undone = (n) => { while (n.firstChild) n.parentNode.insertBefore(n.firstChild, n); n.remove(); };

      // What's been done, to be undone: the box's contents before each step.
      const done = new WeakMap();
      const paths = (host, p) => [0, 2].map((i) => { const out = [p[i + 1]]; for (let n = p[i]; n !== host; n = n.parentNode) out.unshift(index(n)); return out; });
      const snap = (host, p) => ({ nodes: Array.from(host.childNodes, (c) => c.cloneNode(true)), at: paths(host, p) });
      const restore = (host, s) => {
        host.replaceChildren(...s.nodes);
        const at = s.at.map((path) => { let n = host; for (const i of path.slice(0, -1)) n = n.childNodes[i] || n; return [n, Math.min(path[path.length - 1], lengthOf(n))]; });
        return [...at[0], ...at[1]];
      };
      const caretOf = (host, sel) => {
        const p = now(sel);
        if (p && host.contains(p[0]) && host.contains(p[2])) return ordered(p);
        const r = document.createRange();
        r.selectNodeContents(host);
        return [host, r.endOffset, host, r.endOffset];
      };
      const edit = (host, type, data) => {
        const sel = selectionOf(host.ownerDocument);
        let p = caretOf(host, sel);
        if (type === 'back') {                     // (what an input method goes on putting together: selected, to be replaced)
          if (p[0].nodeType === 3 && p[0] === p[2]) set(sel, [p[0], Math.max(0, p[1] - Array.from(p[0].data.slice(0, p[1])).slice(-data).join('').length), p[0], p[3]]);
          return true;
        }
        const plain = (host.getAttribute('contenteditable') || '').toLowerCase() === 'plaintext-only';
        const h = done.get(host) || { undo: [], redo: [], left: null, last: '' };
        done.set(host, h);
        if (h.left !== null && h.left !== host.innerHTML) { h.undo.length = h.redo.length = 0; h.last = ''; }   // (a script's put something else there)
        const wasAt = paths(host, p), some = p[0] !== p[2] || p[1] !== p[3];
        if (type === 'historyUndo' || type === 'historyRedo') {
          const from = type === 'historyUndo' ? h.undo : h.redo, to = type === 'historyUndo' ? h.redo : h.undo;
          if (!from.length) return false;
          to.push(snap(host, p));
          p = restore(host, from.pop());
          set(sel, p);
          h.left = host.innerHTML;
          h.last = '';
          return true;
        }
        const typed = type === 'insertText', letters = typed && data !== ' ' ? 'typed' : /^deleteContent/.test(type) && !some ? type : '';
        const goes = letters && letters === h.last && h.at && String(h.at) === String(wasAt) || typed && some && h.last === 'typed';
        const before = goes ? null : snap(host, p);
        const command = type === 'command' ? data.name : '', now2 = h.pending && String(h.pending.at) === String(wasAt) ? h.pending : null;
        h.pending = null;
        let to;
        if (command) {
          const m = MARKS[command];
          if (m && command !== 'createlink' && !some) {      // (nothing selected: what's typed next is to be so)
            const marks = now2 ? now2.marks : {};
            marks[command] = !(command in marks ? marks[command] : marked(host, p[0], m));
            h.pending = { at: wasAt, marks };
            return true;
          }
          let q = p;
          if (command === 'insertunorderedlist' || command === 'insertorderedlist') listed(host, p, command === 'insertorderedlist' ? 'ol' : 'ul');
          else if (command === 'formatblock') {
            const tag = String(data.value).replace(/[<>]/g, '').toLowerCase();
            if (!/^(p|div|h[1-6]|pre|blockquote|address)$/.test(tag)) return false;
            for (const b of blocksIn(host, p)) if (!/^(LI|TD|TH)$/.test(b.nodeName)) { const c = renamed(b, tag); if (q[0] === b) q = [c, q[1], q[2], q[3]]; if (q[2] === b) q = [q[0], q[1], c, q[3]]; }
          } else if (command === 'indent') {
            indented(host, p);
          } else if (command === 'outdent') {
            const to2 = outdented(host, p);
            if (!to2) return false;
            q = to2;
          } else if (/^justify/.test(command)) {
            for (const b of blocksIn(host, p)) b.style.textAlign = command.slice(7) === 'full' ? 'justify' : command.slice(7);
          } else if (command === 'inserthtml') {
            to = some ? cut(host, p) : [p[0], p[1]];
            const r = document.createRange();
            r.setStart(...to);
            r.collapse(true);
            const f = r.createContextualFragment(String(data.value));
            for (const x of f.querySelectorAll('script')) x.remove();
            const at = blockIn(host, to[0]), join = !!data.pasted;
            if (join && f.childNodes.length === 1 && simple(f.firstChild)) undone(f.firstChild);
            if (Array.from(f.childNodes).some(block) && at !== host && !/^(TD|TH|PRE)$/.test(at.nodeName)) {     // (blocks: between what's before and after)
              if (at.nodeName === 'LI') for (const c of Array.from(f.childNodes)) {      // (in a list: its items)
                if (LISTS.test(c.nodeName)) undone(c);
                else if (/^(P|DIV)$/.test(c.nodeName)) renamed(c, 'li');
                else { const li = document.createElement('li'); c.replaceWith(li); li.appendChild(c); }
              }
              const starts = !blank(at);
              let next = paragraph(host, to)[0];
              next = blockIn(host, next);
              const goes_on = !blank(next), same = (n) => simple(n) || n.nodeName === 'LI' && at.nodeName === 'LI';
              let last = f.lastChild, end = null;
              if (join && goes_on && last !== f.firstChild && same(last)) {
                end = document.createTextNode('');
                next.insertBefore(end, next.firstChild);
                while (last.firstChild) next.insertBefore(last.firstChild, end);
                last.remove();
                last = f.lastChild;
              }
              if (join && starts && same(f.firstChild)) {
                const c = f.firstChild;
                while (c.firstChild) at.appendChild(c.firstChild);
                if (c === last) last = at;
                c.remove();
              }
              next.parentNode.insertBefore(f, next);
              if (!starts) at.remove();
              if (!goes_on) next.remove();
              if (end) { to = [end.parentNode, index(end)]; end.remove(); }
              else to = last.nodeType === 1 && !atom(last) ? [last, last.childNodes.length] : [last.parentNode, index(last) + 1];
            } else {
              const last = f.lastChild, held = to[0].nodeType === 1 && to[0].childNodes[to[1]];
              r.insertNode(f);
              // (Text beside text: one. The rest of the line stays a text of its own.)
              const start = r.startContainer, first = start.nodeType === 3 ? start.nextSibling : null;
              if (first && first !== last && first.nodeType === 3) { start.data += first.data; first.remove(); }
              if (last && held && held.nodeName === 'BR' && !held.nextSibling) held.remove();
              if (last) to = last.nodeType === 3 ? [last, last.data.length] : simple(last) ? [last, last.childNodes.length] : [last.parentNode, index(last) + 1];
            }
            q = [...to, ...to];
          } else if (command === 'unlink') {
            if (some) q = mark(host, p, 'createlink', false);
            else { const a = holder(host, p[0], /^A$/); if (!a) return false; while (a.firstChild) a.parentNode.insertBefore(a.firstChild, a); a.remove(); }
          } else if (command === 'removeformat') {
            for (const name of ['bold', 'italic', 'underline', 'strikethrough', 'subscript', 'superscript'])
              if (textsIn(host, q).some(([t]) => holder(host, t, MARKS[name].are))) q = mark(host, q, name, false);
          } else if (m || COLOURS[command]) {
            if (!some || command === 'fontsize' && !/^[1-7]$/.test(data.value)) return false;
            q = mark(host, p, command, command === 'createlink' || !m || !textsIn(host, p).every(([t]) => marked(host, t, m)), data.value);
          } else {
            return false;
          }
          const there = (n) => n !== host && !host.contains(n);
          if (there(q[0]) || there(q[2])) { const e = document.createRange(); e.selectNodeContents(host); q = [host, e.endOffset, host, e.endOffset]; }
          h.undo.push(before);
          h.redo.length = 0;
          h.last = '';
          for (const i of [1, 3]) q[i] = Math.min(q[i], lengthOf(q[i - 1]));
          set(sel, q);
          h.left = host.innerHTML;
          return true;
        }
        if (type === 'insertText' || type === 'insertFromPaste') {
          const kept = now2 && now2.marks;
          to = some ? cut(host, p) : [p[0], p[1]];
          const lines = String(data).replace(/\r\n?/g, '\n').split('\n');
          lines.forEach((line, i) => {
            if (i) to = plain ? lineBreak(host, to) : paragraph(host, to);
            if (line) to = write(host, to, line);
            for (const name of kept && line ? Object.keys(kept) : []) {
              const q = [to[0], to[1] - line.length, to[0], to[1]];
              if (marked(host, to[0], MARKS[name]) !== kept[name]) to = mark(host, q, name, kept[name]).slice(2);
            }
          });
        } else if (type === 'insertParagraph' || type === 'insertLineBreak') {
          to = some ? cut(host, p) : [p[0], p[1]];
          to = type === 'insertLineBreak' || plain ? lineBreak(host, to) : paragraph(host, to);
        } else if (/^delete/.test(type)) {
          if (!some) {
            const back = /Backward$/.test(type), other = beside(host, [p[0], p[1]], back);
            if (!other) return false;
            p = back ? [...other, p[0], p[1]] : [p[0], p[1], ...other];
          }
          to = cut(host, p);
        } else {
          return false;
        }
        if (before) { h.undo.push(before); if (h.undo.length > 200) h.undo.shift(); }
        h.redo.length = 0;
        h.last = letters;
        set(sel, [to[0], to[1], to[0], to[1]]);
        h.left = host.innerHTML;
        h.at = paths(host, [to[0], to[1], to[0], to[1]]);
        return true;
      };
      // Editing by a page's scripts, and by an editor's bar: document.execCommand. (A paste isn't theirs to ask for.)
      const PLAIN = { inserttext: 'insertText', delete: 'deleteContentBackward', forwarddelete: 'deleteContentForward', insertparagraph: 'insertParagraph',
                      insertlinebreak: 'insertLineBreak', undo: 'historyUndo', redo: 'historyRedo' };
      const TYPES = { bold: 'formatBold', italic: 'formatItalic', underline: 'formatUnderline', strikethrough: 'formatStrikeThrough', subscript: 'formatSubscript',
                      superscript: 'formatSuperscript', insertunorderedlist: 'insertUnorderedList', insertorderedlist: 'insertOrderedList', createlink: 'insertLink',
                      forecolor: 'formatFontColor', backcolor: 'formatBackColor', hilitecolor: 'formatBackColor', fontname: 'formatFontName', fontsize: 'formatFontSize', indent: 'formatIndent', outdent: 'formatOutdent', removeformat: 'formatRemove',
                      justifyleft: 'formatJustifyLeft', justifycenter: 'formatJustifyCenter', justifyright: 'formatJustifyRight', justifyfull: 'formatJustifyFull',
                      inserthtml: 'insertHTML', formatblock: '', unlink: '' };
      // Copying by a page's own button: what's selected, in the field that has the keyboard or on the
      // page; or what the page itself says when it's told ('copy').
      const copy = (doc, cut) => {
        // (A field with the keyboard; or one a script has just selected in without giving it that, as many of
        // these buttons do.)
        const some = (el) => (el && el.isConnected && el.ownerDocument === doc && /^(INPUT|TEXTAREA)$/.test(el.nodeName) && el.type !== 'password' &&
          typeof el.selectionStart === 'number' && el.selectionStart < el.selectionEnd ? el : null);
        const field = some(doc.activeElement) || some(picked);
        const sel = selectionOf(doc), p = now(sel), at = p && (p[0].nodeType === 1 ? p[0] : p[0].parentElement);
        const d = new DataTransfer();
        if (!(field || at || doc.body || doc.documentElement).dispatchEvent(new ClipboardEvent(cut ? 'cut' : 'copy', { bubbles: true, cancelable: true, composed: true, clipboardData: d }))) {
          if (!d.types.length) return true;
          const h = held(d);
          return copyOut(h.text, h.html);
        }
        if (field) {
          if (!copyOut(field.value.slice(field.selectionStart, field.selectionEnd), '')) return false;
          if (cut && !field.readOnly && !field.disabled) { field.setRangeText(''); field.dispatchEvent(new InputEvent('input', { bubbles: true, inputType: 'deleteByCut' })); }
          return true;
        }
        const text = String(sel);
        if (!text || !copyOut(text, copied(doc))) return false;
        const host = cut ? hostIn(doc) : null;
        if (host && edit(host, 'deleteByCut')) host.dispatchEvent(new InputEvent('input', { bubbles: true, inputType: 'deleteByCut' }));
        return true;
      };
      const known = (name) => name === 'copy' || name === 'cut' || name in PLAIN || name in TYPES || name === 'selectall' || name === 'stylewithcss' || name === 'defaultparagraphseparator';
      const hostIn = (doc) => {
        const p = now(selectionOf(doc)), of = (n) => { let e = n && (n.nodeType === 1 ? n : n.parentElement); if (!e || !e.isContentEditable) return null; while (e.parentElement && e.parentElement.isContentEditable) e = e.parentElement; return e; };
        const a = p && of(p[0]);
        return a && a === of(p[2]) ? a : null;
      };
      const run = (host, name, value) => (name in PLAIN ? edit(host, PLAIN[name], value) : edit(host, 'command', { name, value }));
      let deep = 0;
      const commands = {
        execCommand(command, _ui = false, value = '') {
          const name = String(command).toLowerCase(), host = known(name) ? hostIn(this) : null;
          if (name === 'copy' || name === 'cut') {
            if (deep > 4) return false;
            ++deep;
            try { return copy(this, name === 'cut'); } finally { --deep; }
          }
          if (name === 'stylewithcss' || name === 'defaultparagraphseparator') return true;
          if (name === 'selectall' && host) { set(selectionOf(this), [host, 0, host, host.childNodes.length]); return true; }
          if (!host || deep > 4) return false;
          ++deep;
          try {
            if (!run(host, name, String(value))) return false;
            host.dispatchEvent(new InputEvent('input', { bubbles: true, inputType: PLAIN[name] || TYPES[name], data: name === 'inserttext' ? String(value) : null }));
          } finally { --deep; }
          return true;
        },
        queryCommandSupported(command) { return known(String(command).toLowerCase()); },
        queryCommandEnabled(command) { const name = String(command).toLowerCase(); if (name === 'copy' || name === 'cut') return true; return known(name) && !!hostIn(this); },
        queryCommandIndeterm() { return false; },
        queryCommandState(command) {
          const name = String(command).toLowerCase(), host = hostIn(this), p = host && caretOf(host, selectionOf(this)), m = MARKS[name];
          if (!p) return false;
          if (/^insert(un)?orderedlist$/.test(name)) { const li = itemOf(host, p[0] === host ? host : blockIn(host, p[0])); return !!li && li.parentNode.nodeName === (name === 'insertorderedlist' ? 'OL' : 'UL'); }
          if (/^justify/.test(name)) { const a = styled(p[0]).textAlign, w = name.slice(7); return a === (w === 'full' ? 'justify' : w) || w === 'left' && a === 'start'; }
          if (!m || name === 'createlink') return false;
          const h = done.get(host);
          if (h && h.pending && name in h.pending.marks && String(h.pending.at) === String(paths(host, p))) return h.pending.marks[name];
          const texts = textsIn(host, p);
          return texts.length ? texts.every(([t]) => marked(host, t, m)) : marked(host, p[0], m);
        },
        queryCommandValue(command) {
          const name = String(command).toLowerCase(), host = hostIn(this), p = host && caretOf(host, selectionOf(this));
          if (!p) return '';
          if (name === 'formatblock') { const b = p[0] === host ? host : blockIn(host, p[0]); return b === host || !/^(P|DIV|H[1-6]|PRE|BLOCKQUOTE|ADDRESS)$/.test(b.nodeName) ? '' : b.localName; }
          if (name === 'fontsize') {
            const f = holder(host, p[0].nodeType === 3 ? p[0] : p[0].childNodes[p[1]] || p[0], /^FONT$/), px = parseFloat(styled(p[0]).fontSize) || 16;
            return f && f.getAttribute('size') || String([10, 13, 16, 18, 24, 32, 48].reduce((best, v, i, all) => (Math.abs(v - px) < Math.abs(all[best] - px) ? i : best), 0) + 1);
          }
          if (COLOURS[name]) return styled(p[0]).getPropertyValue(COLOURS[name]);
          return '';
        },
      };
      if (typeof Document === 'function')
        for (const [name, value] of Object.entries(commands)) Object.defineProperty(Document.prototype, name, { value, writable: true, configurable: true, enumerable: true });
      const FORMATS = { formatBold: 'bold', formatItalic: 'italic', formatUnderline: 'underline' };
      const asked = (host, type, data, html) => (type === 'insertFromPaste' && /</.test(html || '') && (host.getAttribute('contenteditable') || '').toLowerCase() !== 'plaintext-only'
        ? edit(host, 'command', { name: 'inserthtml', value: html, pasted: true }) : FORMATS[type] ? edit(host, 'command', { name: FORMATS[type] }) : type === 'command' ? false : edit(host, type, data));
      Object.defineProperty(global, '__xwebEdit', { value: asked, configurable: true, enumerable: false });
      Object.defineProperty(global, '__xwebPasted', { value: (text, html) => { const d = new DataTransfer(); if (text !== undefined) d.setData('text/plain', text); if (html) d.setData('text/html', html); return d; }, configurable: true, enumerable: false });
      const held = (d) => { const text = d.getData('text/plain'), html = d.getData('text/html'); return { text: text || (html ? new DOMParser().parseFromString(html, 'text/html').body.textContent : ''), html: html ? cleaned(html) : '' }; };
      Object.defineProperty(global, '__xwebHeld', { value: held, configurable: true, enumerable: false });
      Object.defineProperty(global, '__xwebCopied', { value: copied, configurable: true, enumerable: false });
      Object.defineProperty(global, '__xwebCleaned', { value: cleaned, configurable: true, enumerable: false });
    }
    Object.defineProperty(global, 'Selection', { value: Selection, writable: true, configurable: true });
    Object.defineProperty(global, 'getSelection', { value: function getSelection() { return selectionOf(document); }, writable: true, configurable: true });
    if (typeof Document === 'function' && !Document.prototype.getSelection)
      Object.defineProperty(Document.prototype, 'getSelection', { value: function getSelection() { return selectionOf(this); }, writable: true, configurable: true });
  }

  // What a text, or a comment, can have done to a part of it.
  if (typeof CharacterData === 'function') {
    const part = (n, at, count) => {
      at >>>= 0; count >>>= 0;
      if (at > n.data.length) throw new DOMException('the offset is past the end of the text', 'IndexSizeError');
      return [at, Math.min(n.data.length, at + count)];
    };
    const own = { substringData(offset, count) { const [a, b] = part(this, offset, count); return this.data.slice(a, b); },
      appendData(data) { this.data += data; },
      insertData(offset, data) { this.replaceData(offset, 0, data); },
      deleteData(offset, count) { this.replaceData(offset, count, ''); },
      replaceData(offset, count, data) { const [a, b] = part(this, offset, count), was = this.data; this.data = was.slice(0, a) + data + was.slice(b); } };
    for (const name of Object.keys(own))
      if (!CharacterData.prototype[name]) Object.defineProperty(CharacterData.prototype, name, { value: own[name], writable: true, configurable: true, enumerable: true });
  }
  // Text.splitText (Svelte's hydration splits text nodes: news.daum.net).
  if (typeof Text === 'function' && !Text.prototype.splitText)
    Object.defineProperty(Text.prototype, 'splitText', { configurable: true, writable: true, value: function splitText(offset) {
      offset = offset >>> 0;
      const data = this.data;
      if (offset > data.length) throw new DOMException('the offset is past the end of the text', 'IndexSizeError');
      const rest = (this.ownerDocument || document).createTextNode(data.slice(offset));
      this.data = data.slice(0, offset);
      if (this.parentNode) this.parentNode.insertBefore(rest, this.nextSibling);
      return rest;
    } });
  if (typeof Text === 'function')   // (the native one gave only its own text)
    Object.defineProperty(Text.prototype, 'wholeText', { configurable: true, enumerable: true, get() {
      let first = this, last = this, text = '';
      while (first.previousSibling && first.previousSibling.nodeType === 3) first = first.previousSibling;
      while (last.nextSibling && last.nextSibling.nodeType === 3) last = last.nextSibling;
      for (let n = first; ; n = n.nextSibling) { text += n.data; if (n === last) break; }
      return text;
    } });

  // Element.checkVisibility(): whether it's rendered at all (no display:none on the way up,
  // nor content-visibility), and if asked, visible and not transparent.
  if (typeof Element === 'function' && !Element.prototype.checkVisibility)
    Object.defineProperty(Element.prototype, 'checkVisibility', { configurable: true, writable: true, value: function checkVisibility(options) {
      const o = options || {};
      if (!this.isConnected) return false;
      for (let e = this; e && e.nodeType === 1; e = e.parentElement) {
        const cs = getComputedStyle(e);
        if (cs.display === 'none' || e.hidden || (e.style && e.style.display === 'none')) return false;
        if ((o.opacityProperty || o.checkOpacity) && Number(cs.opacity) === 0) return false;
      }
      if ((o.visibilityProperty || o.checkVisibilityCSS) && getComputedStyle(this).visibility !== 'visible') return false;
      return true;
    } });

  // DOMPoint and DOMMatrix (Geometry Interfaces): a 4x4 matrix, m11..m44 with a..f the 2D
  // part, as CSS transforms and canvases use it (apple.com's gallery builds them).
  if (typeof global.DOMMatrix !== 'function') {
    class DOMPointReadOnly {
      constructor(x = 0, y = 0, z = 0, w = 1) { this._p = [Number(x), Number(y), Number(z), Number(w)]; }
      get x() { return this._p[0]; } get y() { return this._p[1]; } get z() { return this._p[2]; } get w() { return this._p[3]; }
      static fromPoint(o = {}) { return new this(o.x, o.y, o.z, o.w === undefined ? 1 : o.w); }
      matrixTransform(m) { return DOMMatrixReadOnly.fromMatrix(m).transformPoint(this); }
      toJSON() { return { x: this.x, y: this.y, z: this.z, w: this.w }; }
    }
    class DOMPoint extends DOMPointReadOnly {
      set x(v) { this._p[0] = Number(v); } set y(v) { this._p[1] = Number(v); } set z(v) { this._p[2] = Number(v); } set w(v) { this._p[3] = Number(v); }
      get x() { return this._p[0]; } get y() { return this._p[1]; } get z() { return this._p[2]; } get w() { return this._p[3]; }
    }
    const NAMES = ['m11', 'm12', 'm13', 'm14', 'm21', 'm22', 'm23', 'm24', 'm31', 'm32', 'm33', 'm34', 'm41', 'm42', 'm43', 'm44'];
    const ident = () => [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1];
    // r = a after b, as the spec multiplies: a * b, column-major (m[c*4+r]).
    const mul = (a, b) => {
      const r = new Array(16);
      for (let c = 0; c < 4; c++)
        for (let row = 0; row < 4; row++) {
          let v = 0;
          for (let k = 0; k < 4; k++) v += a[k * 4 + row] * b[c * 4 + k];
          r[c * 4 + row] = v;
        }
      return r;
    };
    const from6 = (a, b, c, d, e, f) => [a, b, 0, 0, c, d, 0, 0, 0, 0, 1, 0, e, f, 0, 1];
    const rad = (v) => {
      const m = /^(-?[\d.]+(?:e-?\d+)?)(deg|rad|turn|grad)?$/i.exec(String(v).trim());
      if (!m) throw new SyntaxError('not an angle: ' + v);
      const n = parseFloat(m[1]), u = (m[2] || 'deg').toLowerCase();
      return u === 'rad' ? n : u === 'turn' ? n * 2 * Math.PI : u === 'grad' ? n * Math.PI / 200 : n * Math.PI / 180;
    };
    const px = (v) => parseFloat(v) || 0;
    // A CSS transform list, function by function.
    const parseTransform = (text) => {
      let m = ident(), two = true;
      const re = /([a-zA-Z0-9]+)\(([^)]*)\)/g;
      let f;
      const src = String(text).trim();
      if (src === '' || src === 'none') return [m, true];
      let consumed = 0;
      while ((f = re.exec(src))) {
        consumed += f[0].length;
        const name = f[1].toLowerCase(), args = f[2].split(/\s*,\s*|\s+/).filter(x => x !== '');
        let t;
        switch (name) {
          case 'matrix': t = from6(...args.map(Number)); break;
          case 'matrix3d': t = args.map(Number); two = false; break;
          case 'translate': t = from6(1, 0, 0, 1, px(args[0]), px(args[1] || 0)); break;
          case 'translatex': t = from6(1, 0, 0, 1, px(args[0]), 0); break;
          case 'translatey': t = from6(1, 0, 0, 1, 0, px(args[0])); break;
          case 'translate3d': t = ident(); t[12] = px(args[0]); t[13] = px(args[1]); t[14] = px(args[2]); if (t[14]) two = false; break;
          case 'scale': t = from6(Number(args[0]), 0, 0, Number(args[1] === undefined ? args[0] : args[1]), 0, 0); break;
          case 'scalex': t = from6(Number(args[0]), 0, 0, 1, 0, 0); break;
          case 'scaley': t = from6(1, 0, 0, Number(args[0]), 0, 0); break;
          case 'rotate': case 'rotatez': { const r = rad(args[0]); t = from6(Math.cos(r), Math.sin(r), -Math.sin(r), Math.cos(r), 0, 0); break; }
          case 'skew': t = from6(1, Math.tan(rad(args[1] || 0)), Math.tan(rad(args[0])), 1, 0, 0); break;
          case 'skewx': t = from6(1, 0, Math.tan(rad(args[0])), 1, 0, 0); break;
          case 'skewy': t = from6(1, Math.tan(rad(args[0])), 0, 1, 0, 0); break;
          default: throw new SyntaxError("can't parse the transform '" + src + "'");
        }
        if (t.length !== 16 || t.some(x => !Number.isFinite(x))) throw new SyntaxError("can't parse the transform '" + src + "'");
        m = mul(m, t);
      }
      if (!consumed) throw new SyntaxError("can't parse the transform '" + src + "'");
      return [m, two];
    };
    class DOMMatrixReadOnly {
      constructor(init) {
        let m = ident(), two = true;
        if (typeof init === 'string') [m, two] = parseTransform(init);
        else if (init instanceof DOMMatrixReadOnly) { m = init._m.slice(); two = init._2d; }
        else if (init && typeof init.length === 'number') {
          const a = Array.from(init, Number);
          if (a.length === 6) m = from6(...a);
          else if (a.length === 16) { m = a; two = false; }
          else throw new TypeError('a matrix takes 6 or 16 numbers');
        }
        this._m = m;
        this._2d = two;
      }
      get is2D() { return this._2d; }
      get isIdentity() { return this._m.every((v, i) => v === (i % 5 === 0 ? 1 : 0)); }
      get a() { return this._m[0]; } get b() { return this._m[1]; } get c() { return this._m[4]; }
      get d() { return this._m[5]; } get e() { return this._m[12]; } get f() { return this._m[13]; }
      static fromMatrix(o = {}) {
        if (o instanceof DOMMatrixReadOnly) { const r = new this(); r._m = o._m.slice(); r._2d = o._2d; return r; }
        const r = new this();
        const two = o.is2D !== undefined ? !!o.is2D
          : ['m13', 'm14', 'm23', 'm24', 'm31', 'm32', 'm34', 'm43'].every(n => !o[n]) && (o.m33 === undefined || o.m33 === 1) && (o.m44 === undefined || o.m44 === 1);
        r._m = NAMES.map((n, i) => o[n] !== undefined ? Number(o[n]) : ({ m11: o.a, m12: o.b, m21: o.c, m22: o.d, m41: o.e, m42: o.f })[n] ?? (i % 5 === 0 ? 1 : 0));
        r._2d = two;
        return r;
      }
      static fromFloat32Array(a) { return new this(Array.from(a)); }
      static fromFloat64Array(a) { return new this(Array.from(a)); }
      multiply(o) { return new DOMMatrix(this).multiplySelf(o); }
      translate(x = 0, y = 0, z = 0) { return new DOMMatrix(this).translateSelf(x, y, z); }
      scale(sx = 1, sy = sx, sz = 1, ox = 0, oy = 0, oz = 0) { return new DOMMatrix(this).scaleSelf(sx, sy, sz, ox, oy, oz); }
      scaleNonUniform(sx = 1, sy = 1) { return new DOMMatrix(this).scaleSelf(sx, sy, 1); }
      scale3d(s = 1, ox = 0, oy = 0, oz = 0) { return new DOMMatrix(this).scaleSelf(s, s, s, ox, oy, oz); }
      rotate(x = 0, y, z) { return new DOMMatrix(this).rotateSelf(x, y, z); }
      skewX(a = 0) { return new DOMMatrix(this).skewXSelf(a); }
      skewY(a = 0) { return new DOMMatrix(this).skewYSelf(a); }
      flipX() { return new DOMMatrix(this).multiplySelf(new DOMMatrix([-1, 0, 0, 1, 0, 0])); }
      flipY() { return new DOMMatrix(this).multiplySelf(new DOMMatrix([1, 0, 0, -1, 0, 0])); }
      inverse() { return new DOMMatrix(this).invertSelf(); }
      transformPoint(p = {}) {
        const m = this._m, x = p.x || 0, y = p.y || 0, z = p.z || 0, w = p.w === undefined ? 1 : p.w;
        return new DOMPoint(m[0] * x + m[4] * y + m[8] * z + m[12] * w, m[1] * x + m[5] * y + m[9] * z + m[13] * w,
                            m[2] * x + m[6] * y + m[10] * z + m[14] * w, m[3] * x + m[7] * y + m[11] * z + m[15] * w);
      }
      toFloat32Array() { return new Float32Array(this._m); }
      toFloat64Array() { return new Float64Array(this._m); }
      toJSON() { const o = { a: this.a, b: this.b, c: this.c, d: this.d, e: this.e, f: this.f, is2D: this.is2D, isIdentity: this.isIdentity }; NAMES.forEach((n, i) => { o[n] = this._m[i]; }); return o; }
      toString() {
        if (!this._m.every(Number.isFinite)) throw new DOMException('the matrix has non-finite values', 'InvalidStateError');
        return this._2d ? 'matrix(' + [this.a, this.b, this.c, this.d, this.e, this.f].join(', ') + ')' : 'matrix3d(' + this._m.join(', ') + ')';
      }
    }
    NAMES.forEach((n, i) => Object.defineProperty(DOMMatrixReadOnly.prototype, n, { get() { return this._m[i]; }, configurable: true, enumerable: true }));
    class DOMMatrix extends DOMMatrixReadOnly {
      multiplySelf(o) { const b = DOMMatrixReadOnly.fromMatrix(o); this._m = mul(this._m, b._m); this._2d = this._2d && b._2d; return this; }
      preMultiplySelf(o) { const b = DOMMatrixReadOnly.fromMatrix(o); this._m = mul(b._m, this._m); this._2d = this._2d && b._2d; return this; }
      translateSelf(x = 0, y = 0, z = 0) { const t = ident(); t[12] = Number(x); t[13] = Number(y); t[14] = Number(z); this._m = mul(this._m, t); if (z) this._2d = false; return this; }
      scaleSelf(sx = 1, sy = sx, sz = 1, ox = 0, oy = 0, oz = 0) {
        this.translateSelf(ox, oy, oz);
        const t = ident(); t[0] = Number(sx); t[5] = Number(sy); t[10] = Number(sz);
        this._m = mul(this._m, t); if (sz !== 1) this._2d = false;
        return this.translateSelf(-ox, -oy, -oz);
      }
      scale3dSelf(s = 1, ox = 0, oy = 0, oz = 0) { return this.scaleSelf(s, s, s, ox, oy, oz); }
      rotateSelf(x = 0, y, z) {
        if (y === undefined && z === undefined) { z = x; x = 0; y = 0; }
        const rz = (z || 0) * Math.PI / 180, ry = (y || 0) * Math.PI / 180, rx = (x || 0) * Math.PI / 180;
        if (rz) { const t = from6(Math.cos(rz), Math.sin(rz), -Math.sin(rz), Math.cos(rz), 0, 0); this._m = mul(this._m, t); }
        if (ry) { const t = ident(); t[0] = Math.cos(ry); t[2] = -Math.sin(ry); t[8] = Math.sin(ry); t[10] = Math.cos(ry); this._m = mul(this._m, t); this._2d = false; }
        if (rx) { const t = ident(); t[5] = Math.cos(rx); t[6] = Math.sin(rx); t[9] = -Math.sin(rx); t[10] = Math.cos(rx); this._m = mul(this._m, t); this._2d = false; }
        return this;
      }
      skewXSelf(a = 0) { this._m = mul(this._m, from6(1, 0, Math.tan(a * Math.PI / 180), 1, 0, 0)); return this; }
      skewYSelf(a = 0) { this._m = mul(this._m, from6(1, Math.tan(a * Math.PI / 180), 0, 1, 0, 0)); return this; }
      invertSelf() {
        const m = this._m, inv = new Array(16);
        inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
        inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
        inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
        inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
        inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
        inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
        inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
        inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
        inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
        inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
        inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
        inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
        inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
        inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
        inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
        inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
        const det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
        if (!det) { this._m = new Array(16).fill(NaN); this._2d = false; return this; }
        this._m = inv.map(v => v / det);
        return this;
      }
      setMatrixValue(text) { [this._m, this._2d] = parseTransform(text); return this; }
    }
    NAMES.forEach((n, i) => Object.defineProperty(DOMMatrix.prototype, n, {
      get() { return this._m[i]; }, set(v) { this._m[i] = Number(v); if (!/^m(11|12|21|22|41|42)$/.test(n)) this._2d = false; }, configurable: true, enumerable: true }));
    for (const [k, i] of [['a', 0], ['b', 1], ['c', 4], ['d', 5], ['e', 12], ['f', 13]])
      Object.defineProperty(DOMMatrix.prototype, k, { get() { return this._m[i]; }, set(v) { this._m[i] = Number(v); }, configurable: true, enumerable: true });
    for (const C of [DOMPointReadOnly, DOMPoint, DOMMatrixReadOnly, DOMMatrix])
      Object.defineProperty(global, C.name, { value: C, writable: true, configurable: true });
    Object.defineProperty(global, 'WebKitCSSMatrix', { value: DOMMatrix, writable: true, configurable: true });
    // An <svg>'s own makers of geometry: Modernizr's SVG test is that createSVGRect is there
    // (python.org's icons hide behind its .no-svg).
    if (global.SVGSVGElement && global.SVGSVGElement.prototype) {
      const proto = global.SVGSVGElement.prototype;
      const methods = {
        createSVGRect() { return typeof DOMRect === 'function' ? new DOMRect(0, 0, 0, 0) : { x: 0, y: 0, width: 0, height: 0 }; },
        createSVGPoint() { return new DOMPoint(0, 0); },
        createSVGMatrix() { return new DOMMatrix(); },
        createSVGNumber() { return { value: 0 }; },
        createSVGTransform() { return { type: 1, matrix: new DOMMatrix(), angle: 0, setMatrix(m) { this.matrix = new DOMMatrix([m.a, m.b, m.c, m.d, m.e, m.f]); } }; },
      };
      for (const [k, f] of Object.entries(methods))
        if (!(k in proto)) Object.defineProperty(proto, k, { value: f, writable: true, configurable: true });
    }
  }

  // DOMTokenLists over attributes other than class: iframe.sandbox, relList (MDN's live
  // samples read iframe.sandbox.toString()). Indexable, live, as classList is.
  {
    const lists = new WeakMap(), native = global.__xwebTokens;
    delete global.__xwebTokens;
    const tokenList = (el, attr) => {
      let byAttr = lists.get(el);
      if (!byAttr) lists.set(el, (byAttr = new Map()));
      const list = native(el, attr, byAttr.get(attr));
      byAttr.set(attr, list);
      return list;
    };
    const tokenProp = (C, name, attr) => {
      if (typeof C !== 'function' || Object.getOwnPropertyDescriptor(C.prototype, name)) return;
      Object.defineProperty(C.prototype, name, { configurable: true, enumerable: true,
        get() { return tokenList(this, attr); }, set(v) { this.setAttribute(attr, String(v)); } });
    };
    tokenProp(global.HTMLIFrameElement, 'sandbox', 'sandbox');
    for (const C of [global.HTMLAnchorElement, global.HTMLAreaElement, global.HTMLLinkElement, global.HTMLFormElement]) tokenProp(C, 'relList', 'rel');
    tokenProp(global.HTMLLinkElement, 'sizes', 'sizes');
    tokenProp(global.HTMLOutputElement, 'htmlFor', 'for');
    tokenProp(global.Element, 'part', 'part');
    if (typeof HTMLIFrameElement === 'function') {
      if (!Object.getOwnPropertyDescriptor(HTMLIFrameElement.prototype, 'allow'))
        Object.defineProperty(HTMLIFrameElement.prototype, 'allow', { configurable: true, enumerable: true,
          get() { return this.getAttribute('allow') || ''; }, set(v) { this.setAttribute('allow', String(v)); } });
      if (!Object.getOwnPropertyDescriptor(HTMLIFrameElement.prototype, 'allowFullscreen'))
        Object.defineProperty(HTMLIFrameElement.prototype, 'allowFullscreen', { configurable: true, enumerable: true,
          get() { return this.hasAttribute('allowfullscreen'); }, set(v) { if (v) this.setAttribute('allowfullscreen', ''); else this.removeAttribute('allowfullscreen'); } });
    }
  }

  // IntersectionObserverEntry (feature checks look for it: inflearn's quicklink).
  // Its fields are the prototype's getters, as in a browser: polyfills check for
  // 'intersectionRatio' in its prototype, and without it put their own observer in place
  // of ours (lguplus.com's polled every element, and the page stood still for 20 s).
  if (typeof global.IntersectionObserverEntry !== 'function') {
    class IntersectionObserverEntry {
      constructor(init = {}) {
        Object.defineProperty(this, '_init', { value: Object.assign({ time: 0, rootBounds: null, boundingClientRect: null, intersectionRect: null,
                                                                      isIntersecting: false, intersectionRatio: 0, target: null }, init) });
      }
      get time() { return this._init.time; }
      get rootBounds() { return this._init.rootBounds; }
      get boundingClientRect() { return this._init.boundingClientRect; }
      get intersectionRect() { return this._init.intersectionRect; }
      get isIntersecting() { return this._init.isIntersecting; }
      get isVisible() { return false; }
      get intersectionRatio() { return this._init.intersectionRatio; }
      get target() { return this._init.target; }
    }
    Object.defineProperty(global, 'IntersectionObserverEntry', { value: IntersectionObserverEntry, writable: true, configurable: true });
  }

  // Notification: there, but never allowed (no notifications from pages yet).
  if (typeof global.Notification !== 'function' && typeof EventTarget === 'function') {
    class Notification extends EventTarget {
      constructor() { super(); throw new TypeError('notifications are not allowed'); }
      static get permission() { return 'denied'; }
      static requestPermission(callback) { if (typeof callback === 'function') setTimeout(() => callback('denied')); return Promise.resolve('denied'); }
      static get maxActions() { return 0; }
    }
    Object.defineProperty(global, 'Notification', { value: Notification, writable: true, configurable: true });
  }

  // WebSocket, carried by the browser (__xwebSocketOpen and the rest: it connects, through
  // xfetch); where none can open (a worker's, a viewer without them), its connection fails
  // as a browser's does when the server can't be reached: an error, then the close.
  // EventSource: there, but its connections fail. Without them at all aljazeera.com's
  // GraphQL client threw at startup and the page stayed "Loading".
  const socketNative = typeof global.__xwebSocketOpen === 'function'
    ? { open: global.__xwebSocketOpen, send: global.__xwebSocketSend, close: global.__xwebSocketClose } : null;
  delete global.__xwebSocketOpen;
  delete global.__xwebSocketSend;
  delete global.__xwebSocketClose;
  if (typeof global.WebSocket !== 'function' && typeof EventTarget === 'function') {
    class CloseEvent extends Event {
      constructor(type, init = {}) {
        super(type, init);
        Object.defineProperties(this, { code: { value: init.code || 0 }, reason: { value: String(init.reason || '') }, wasClean: { value: !!init.wasClean } });
      }
    }
    const utf8Length = (s) => new TextEncoder().encode(s).length;
    const tokenChars = /^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/;
    class WebSocket extends EventTarget {
      constructor(url, protocols) {
        super();
        let u;
        try { u = new URL(String(url), baseURL()); } catch (e) { throw new DOMException('The URL is invalid.', 'SyntaxError'); }
        if (u.protocol === 'http:') u.protocol = 'ws:';
        else if (u.protocol === 'https:') u.protocol = 'wss:';
        if (u.protocol !== 'ws:' && u.protocol !== 'wss:' || u.hash) throw new DOMException('The URL\'s scheme must be ws or wss.', 'SyntaxError');
        if (u.protocol === 'ws:' && typeof location === 'object' && location && location.protocol === 'https:')
          throw new DOMException('An insecure WebSocket connection may not be initiated from a page loaded over HTTPS.', 'SecurityError');
        const list = protocols === undefined ? [] : typeof protocols === 'string' ? [protocols] : Array.from(protocols, String);
        for (let i = 0; i < list.length; i++)
          if (!tokenChars.test(list[i]) || list.indexOf(list[i]) !== i) throw new DOMException('The subprotocol \'' + list[i] + '\' is invalid.', 'SyntaxError');
        Object.defineProperty(this, 'url', { value: u.href });
        this._state = 0;
        this._protocol = this._extensions = '';
        this._binaryType = 'blob';
        this._buffered = 0;
        this._failing = false;
        this.onopen = this.onmessage = this.onerror = this.onclose = null;
        this._id = socketNative ? socketNative.open(u.href, list.join(','), (kind, a, b, c) => this._event(kind, a, b, c)) : 0;
        if (!this._id) setTimeout(() => this._event('close', 1006, '', false), 0);
      }
      get readyState() { return this._state; }
      get bufferedAmount() { return this._buffered; }
      get protocol() { return this._protocol; }
      get extensions() { return this._extensions; }
      get binaryType() { return this._binaryType; }
      set binaryType(v) { if (v === 'blob' || v === 'arraybuffer') this._binaryType = v; }
      _event(kind, a, b, c) {
        if (this._state === 3) return;
        if (kind === 'open') {
          if (this._state !== 0) return;
          this._state = 1;
          this._protocol = String(a || '');
          this._extensions = String(b || '');
          this.dispatchEvent(new Event('open'));
        } else if (kind === 'message') {
          if (this._state !== 1) return;
          const data = !a ? b : this._binaryType === 'arraybuffer' ? b : new Blob([b]);
          this.dispatchEvent(new MessageEvent('message', { data, origin: new URL(this.url).origin }));
        } else if (kind === 'close') {
          const clean = !!c && !this._failing;
          this._state = 3;
          this._id = 0;
          if (!clean) this.dispatchEvent(new Event('error'));
          this.dispatchEvent(new CloseEvent('close', { code: clean ? a : 1006, reason: clean ? b : '', wasClean: clean }));
        }
      }
      send(data) {
        if (this._state === 0) throw new DOMException('Still in CONNECTING state.', 'InvalidStateError');
        let out;
        if (typeof data === 'string') out = data;
        else if (data instanceof ArrayBuffer) out = data;
        else if (ArrayBuffer.isView(data)) out = data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength);
        else if (data instanceof Blob) out = toBytes(data).slice().buffer;
        else out = String(data);
        if (this._state !== 1) {   // closing or closed: counted, not sent
          this._buffered += typeof out === 'string' ? utf8Length(out) : out.byteLength;
          return;
        }
        socketNative.send(this._id, out);
      }
      close(code, reason) {
        if (code !== undefined) {
          code = Math.min(65535, Math.max(0, Math.round(Number(code) || 0)));   // ([Clamp] unsigned short)
          if (code !== 1000 && (code < 3000 || code > 4999)) throw new DOMException('The close code must be 1000 or from 3000 to 4999.', 'InvalidAccessError');
        }
        reason = reason === undefined ? '' : String(reason);
        if (utf8Length(reason) > 123) throw new DOMException('The close reason must not be more than 123 bytes.', 'SyntaxError');
        if (this._state >= 2) return;
        // Closed before it opened: its connection fails (an error, and code 1006).
        if (this._state === 0) this._failing = true;
        this._state = 2;
        if (this._id) socketNative.close(this._id, code === undefined ? 0 : code, reason);
      }
    }
    for (const [k, v] of [['CONNECTING', 0], ['OPEN', 1], ['CLOSING', 2], ['CLOSED', 3]]) {
      Object.defineProperty(WebSocket, k, { value: v });
      Object.defineProperty(WebSocket.prototype, k, { value: v });
    }
    class EventSource extends EventTarget {
      constructor(url, init = {}) {
        super();
        Object.defineProperties(this, { url: { value: new URL(String(url), baseURL()).href }, withCredentials: { value: !!init.withCredentials } });
        this._state = 0;
        this.onopen = this.onmessage = this.onerror = null;
        setTimeout(() => { if (this._state !== 2) { this._state = 2; this.dispatchEvent(new Event('error')); } }, 0);
      }
      get readyState() { return this._state; }
      close() { this._state = 2; }
    }
    for (const [k, v] of [['CONNECTING', 0], ['OPEN', 1], ['CLOSED', 2]]) {
      Object.defineProperty(EventSource, k, { value: v });
      Object.defineProperty(EventSource.prototype, k, { value: v });
    }
    for (const [name, value] of [['WebSocket', WebSocket], ['EventSource', EventSource], ['CloseEvent', CloseEvent]])
      if (typeof global[name] !== 'function') Object.defineProperty(global, name, { value, writable: true, configurable: true });
  }

  // FileList, FileReader, DataTransfer: what file handling asks of its environment (no
  // file chooser yet, so a list is empty), checked for by name: aljazeera.com's app
  // stopped at `instanceof FileList`.
  if (typeof global.FileList !== 'function' && typeof EventTarget === 'function') {
    class FileList {
      constructor(files = []) { this._files = Array.from(files); this._files.forEach((f, i) => { this[i] = f; }); }
      get length() { return this._files.length; }
      item(i) { return this._files[i] || null; }
      [Symbol.iterator]() { return this._files[Symbol.iterator](); }
    }
    class FileReader extends EventTarget {
      constructor() { super(); this.readyState = 0; this.result = null; this.error = null; this.onloadstart = this.onprogress = this.onload = this.onloadend = this.onerror = this.onabort = null; }
      _read(blob, how) {
        if (this.readyState === 1) throw new DOMException('The object is already busy reading Blobs.', 'InvalidStateError');
        this.readyState = 1;
        this.result = null;
        const run = this._run = {};
        setTimeout(() => { if (this._run === run) this.dispatchEvent(new Event('loadstart')); }, 0);
        Promise.resolve(how === 'text' ? blob.text() : blob.arrayBuffer()).then(v => {
          if (this._run !== run) return;
          if (how === 'url') {
            let bin = '';
            const a = new Uint8Array(v);
            for (let i = 0; i < a.length; i++) bin += String.fromCharCode(a[i]);
            v = 'data:' + (blob.type || 'application/octet-stream') + ';base64,' + btoa(bin);
          } else if (how === 'binary') {
            let bin = '';
            const a = new Uint8Array(v);
            for (let i = 0; i < a.length; i++) bin += String.fromCharCode(a[i]);
            v = bin;
          }
          this.readyState = 2;
          this.result = v;
          this.dispatchEvent(new Event('load'));
          this.dispatchEvent(new Event('loadend'));
        }, e => {
          if (this._run !== run) return;
          this.readyState = 2;
          this.error = e;
          this.dispatchEvent(new Event('error'));
          this.dispatchEvent(new Event('loadend'));
        });
      }
      readAsText(blob) { this._read(blob, 'text'); }
      readAsArrayBuffer(blob) { this._read(blob, 'buffer'); }
      readAsDataURL(blob) { this._read(blob, 'url'); }
      readAsBinaryString(blob) { this._read(blob, 'binary'); }
      abort() {
        if (this.readyState !== 1) return;
        this._run = null;
        this.readyState = 2;
        this.result = null;
        this.dispatchEvent(new Event('abort'));
        this.dispatchEvent(new Event('loadend'));
      }
    }
    for (const [k, v] of [['EMPTY', 0], ['LOADING', 1], ['DONE', 2]]) {
      Object.defineProperty(FileReader, k, { value: v });
      Object.defineProperty(FileReader.prototype, k, { value: v });
    }
    const kindOf = (type) => { const t = String(type).toLowerCase(); return t === 'text' ? 'text/plain' : t === 'url' ? 'text/uri-list' : t; };
    class DataTransfer {
      constructor() {
        this._data = new Map(); this.dropEffect = 'none'; this.effectAllowed = 'all'; this.files = new FileList();
        // Files put in by a script: they're its files too (an <input>'s are set so).
        const t = this, items = [];
        const files = () => { t.files = new FileList(items.filter((i) => i._file).map((i) => i._file)); };
        const own = { add(what, type) {
          const file = what instanceof Blob;
          if (!file) t.setData(type, what);
          const i = { kind: file ? 'file' : 'string', type: file ? what.type : kindOf(type), _file: file ? what : null, getAsFile() { return this._file; },
                      getAsString(f) { if (!file && typeof f === 'function') setTimeout(() => f(String(what)), 0); }, webkitGetAsEntry() { return null; } };
          items.push(i); if (file) files();
          return i;
        }, remove(n) { const [i] = items.splice(n, 1); if (i && i._file) files(); else if (i) t._data.delete(i.type); },
          clear() { items.length = 0; t._data.clear(); files(); } };
        for (const [k, value] of Object.entries(own)) Object.defineProperty(items, k, { value, writable: true, configurable: true });
        this.items = items;
      }
      get types() { return Array.from(this._data.keys()); }
      setData(type, value) { this._data.set(kindOf(type), String(value)); }
      getData(type) { return this._data.get(kindOf(type)) || ''; }
      clearData(type) { if (type === undefined) this._data.clear(); else this._data.delete(kindOf(type)); }
      setDragImage() {}
    }
    // navigator.clipboard: a page puts text there just after a click or a key in it; it's never read for one.
    if (global.isSecureContext && typeof navigator === 'object' && !navigator.clipboard) {
      const no = (what) => Promise.reject(new DOMException(what, 'NotAllowedError'));
      class ClipboardItem {
        #items;
        constructor(items) { this.#items = Object.entries(items || {}); if (!this.#items.length) throw new TypeError('ClipboardItem: nothing in it'); }
        get types() { return this.#items.map(([t]) => t); }
        get presentationStyle() { return 'unspecified'; }
        async getType(type) {
          const it = this.#items.find(([t]) => t === type);
          if (!it) throw new DOMException('There is none of that type', 'NotFoundError');
          const v = await it[1];
          return v instanceof Blob ? v : new Blob([String(v)], { type });
        }
        static supports(type) { return type === 'text/plain' || type === 'text/html'; }
      }
      class Clipboard extends EventTarget {
        writeText(text) { return copyOut(String(text), '') ? Promise.resolve() : no('Only just after a click or a key on the page'); }
        async write(items) {
          const item = Array.from(items)[0], text = item && item.types.includes('text/plain') ? await (await item.getType('text/plain')).text() : '';
          const html = item && item.types.includes('text/html') ? await (await item.getType('text/html')).text() : '';
          if (!text && !html) return no('Only text can be copied');
          const h = global.__xwebHeld(global.__xwebPasted(text, html));
          if (!copyOut(h.text, h.html)) return no('Only just after a click or a key on the page');
        }
        readText() { return no("The clipboard isn't read for pages: paste instead"); }
        read() { return no("The clipboard isn't read for pages: paste instead"); }
      }
      const board = new Clipboard();
      Object.defineProperty(navigator, 'clipboard', { get() { return board; }, configurable: true, enumerable: true });
      for (const [name, value] of [['Clipboard', Clipboard], ['ClipboardItem', ClipboardItem]]) Object.defineProperty(global, name, { value, writable: true, configurable: true });
    }
    for (const [name, value] of [['FileList', FileList], ['FileReader', FileReader], ['DataTransfer', DataTransfer]])
      if (typeof global[name] !== 'function') Object.defineProperty(global, name, { value, writable: true, configurable: true });
  }

  // Attr nodes: those of the element's attributes map, by name (old jQuery, melon.com), or
  // made by createAttribute and no element's yet.
  if (typeof Element === 'function' && typeof Attr === 'function' && !Element.prototype.getAttributeNode) {
    const value = { get() { return this.ownerElement ? this.ownerElement.getAttribute(this.name) ?? this._v : this._v; },
                    set(v) { v = String(v); if (this.ownerElement) this.ownerElement.setAttribute(this.name, v); else this._v = v; },
                    configurable: true, enumerable: true };
    for (const k of ['value', 'nodeValue', 'textContent']) Object.defineProperty(Attr.prototype, k, value);
    // (The rest are each Attr's own, and read through these from the prototype.)
    for (const k of ['name', 'localName', 'prefix', 'namespaceURI', 'specified', 'ownerElement'])
      Object.defineProperty(Attr.prototype, k, { get() { return Object.getOwnPropertyDescriptor(this, k)?.value ?? null; }, configurable: true, enumerable: true });
    const make = (name, v) => {
      const a = Object.create(Attr.prototype);
      for (const k of ['name', 'nodeName']) Object.defineProperty(a, k, { value: name, enumerable: true });
      Object.defineProperty(a, 'localName', { value: name.slice(name.indexOf(':') + 1), enumerable: true });
      Object.defineProperty(a, 'prefix', { value: name.includes(':') ? name.slice(0, name.indexOf(':')) : null, enumerable: true });
      Object.defineProperty(a, 'nodeType', { value: 2, enumerable: true });
      Object.defineProperty(a, 'specified', { value: true, enumerable: true });
      Object.defineProperty(a, 'namespaceURI', { value: null, enumerable: true });
      Object.defineProperty(a, 'ownerElement', { value: null, writable: true, configurable: true, enumerable: true });
      Object.defineProperty(a, '_v', { value: v, writable: true, configurable: true });
      return a;
    };
    const nodeOf = (el, name) => (el.hasAttribute(name) && Array.prototype.find.call(el.attributes, a => a.name === name)) || null;
    const put = (el, a) => {
      if (!(a instanceof Attr)) throw new TypeError("parameter 1 is not of type 'Attr'");
      if (a.ownerElement === el) return a;
      if (a.ownerElement) throw new DOMException('The attribute is in use by another element.', 'InUseAttributeError');
      const old = nodeOf(el, a.name), was = old && make(old.name, old.value);
      el.setAttribute(a.name, a._v);
      a.ownerElement = el;
      return was;
    };
    const take = (el, name) => {
      const a = nodeOf(el, name);
      if (!a) throw new DOMException("No item with name '" + name + "' was found.", 'NotFoundError');
      el.removeAttribute(name);
      return a;
    };
    const low = (el, n) => (el.namespaceURI === 'http://www.w3.org/1999/xhtml' ? String(n).toLowerCase() : String(n));
    const local = (el, n) => el.getAttributeNames().find(a => a === n || a.endsWith(':' + n)) ?? n;
    const def = (type, methods) => { for (const k in methods) Object.defineProperty(type.prototype, k, { value: methods[k], writable: true, configurable: true, enumerable: true }); };
    def(Element, {
      getAttributeNode(n) { return nodeOf(this, low(this, n)); },
      getAttributeNodeNS(ns, n) { return nodeOf(this, local(this, String(n))); },
      setAttributeNode(a) { return put(this, a); },
      setAttributeNodeNS(a) { return put(this, a); },
      removeAttributeNode(a) { take(this, a.name); a.ownerElement = null; return a; },
    });
    def(Document, {
      createAttribute(n) { return make(String(n).toLowerCase(), ''); },
      createAttributeNS(ns, n) { return make(String(n), ''); },
    });
    // (A map's element is its _el.)
    def(NamedNodeMap, {
      getNamedItemNS(ns, n) { return nodeOf(this._el, local(this._el, String(n))); },
      setNamedItem(a) { return put(this._el, a); },
      setNamedItemNS(a) { return put(this._el, a); },
      removeNamedItem(n) { return take(this._el, low(this._el, n)); },
      removeNamedItemNS(ns, n) { return take(this._el, local(this._el, String(n))); },
    });
  }

  // document.all: every element, by index, id or name, and callable; and, as browsers have
  // it, false as a boolean and typeof "undefined" (old IE checks stay false). Polymer-resin
  // (YouTube) asks `!value && value !== document.all`: with document.all undefined, every
  // undefined binding came back as its "zClosurez" placeholder, and hid what it bound.
  if (typeof global.__xwebHTMLDDA === 'function' && typeof Document === 'function') {
    const mark = global.__xwebHTMLDDA;
    delete global.__xwebHTMLDDA;
    const elements = () => document.getElementsByTagName('*');
    const named = (name) => {
      name = String(name);
      const byId = document.getElementById(name);
      if (byId) return byId;
      const list = [...elements()].filter(e => e.getAttribute('name') === name);
      return list.length ? list[0] : null;
    };
    const item = (k) => {
      if (k === undefined) return null;
      const n = Number(k);
      if (String(k) !== '' && Number.isInteger(n) && n >= 0) return elements()[n] || null;
      return named(k);
    };
    const api = { item, namedItem: (n) => named(n) };
    function HTMLAllCollection() { throw new TypeError('Illegal constructor'); }
    const all = new Proxy(function () {}, {
      get(t, k) {
        if (k === 'length') return elements().length;
        if (k === Symbol.iterator) return function* () { yield* elements(); };
        if (k === Symbol.toStringTag) return 'HTMLAllCollection';
        if (k === 'item' || k === 'namedItem') return api[k];
        if (typeof k === 'string') { const v = item(k); return v === null ? undefined : v; }
        return undefined;
      },
      has(t, k) { return k === 'length' || k === 'item' || k === 'namedItem' || (typeof k === 'string' && item(k) !== null); },
      apply(t, self, args) { return item(args[0]); },
      getPrototypeOf() { return HTMLAllCollection.prototype; },
    });
    mark(all);
    Object.defineProperty(global, 'HTMLAllCollection', { value: HTMLAllCollection, writable: true, configurable: true });
    Object.defineProperty(Document.prototype, 'all', { get() { return all; }, configurable: true, enumerable: true });
  }

  // The namespaced attribute methods, by qualified name (attributes here keep no namespace):
  // setAttributeNS(xlinkNS, 'xlink:href', ...) is xlink:href (YouTube's watch page).
  if (typeof Element === 'function' && !Element.prototype.setAttributeNS) {
    const find = (el, local) => {
      if (el.hasAttribute(local)) return local;
      for (const n of el.getAttributeNames()) if (n.endsWith(':' + local)) return n;
      return null;
    };
    const def = (name, f) => Object.defineProperty(Element.prototype, name, { value: f, writable: true, configurable: true });
    def('setAttributeNS', function setAttributeNS(ns, qname, value) { this.setAttribute(String(qname), value); });
    def('getAttributeNS', function getAttributeNS(ns, local) { const n = find(this, String(local)); return n === null ? null : this.getAttribute(n); });
    def('hasAttributeNS', function hasAttributeNS(ns, local) { return find(this, String(local)) !== null; });
    def('removeAttributeNS', function removeAttributeNS(ns, local) { const n = find(this, String(local)); if (n !== null) this.removeAttribute(n); });
  }

  // Storage: localStorage and sessionStorage's interface (LinkedIn checks instanceof Storage).
  if (typeof global.Storage !== 'function') {
    function Storage() { throw new TypeError('Illegal constructor'); }
    Object.defineProperty(Storage.prototype, Symbol.toStringTag, { value: 'Storage', configurable: true });
    // What's kept is also a property of it: localStorage.token = 'x', delete localStorage.token.
    const kept = new WeakMap(), of = (s) => { const r = kept.get(s); if (!r) throw new TypeError('Illegal invocation'); return r; };
    for (const [name, length] of [['getItem', 1], ['setItem', 2], ['removeItem', 1], ['clear', 0], ['key', 1]]) {
      const f = { [name](...a) {
        if (a.length < length) throw new TypeError(length + (length === 1 ? ' argument' : ' arguments') + ' required, but only ' + a.length + ' present.');
        return name === 'setItem' ? put(of(this), a[0], a[1]) : of(this)[name](...a);
      } }[name];
      Object.defineProperty(f, 'length', { value: length, configurable: true });
      Object.defineProperty(Storage.prototype, name, { value: f, writable: true, enumerable: true, configurable: true });
    }
    Object.defineProperty(Storage.prototype, 'length', { get() { return of(this).length; }, enumerable: true, configurable: true });
    const put = (raw, k, v) => {
      try { raw.setItem(k, v); }
      catch (e) { throw e instanceof Error && e.message === 'QuotaExceededError' ? new DOMException("Setting the value of '" + String(k) + "' exceeded the quota.", 'QuotaExceededError') : e; }
    };
    for (const name of ['localStorage', 'sessionStorage']) {
      const raw = global[name];
      if (!raw || typeof raw !== 'object') continue;
      const own = (t, k) => typeof k !== 'string' || k in t;   // (its methods, and symbols)
      const s = new Proxy(Object.create(Storage.prototype), {
        get(t, k, r) { if (own(t, k)) return Reflect.get(t, k, r); const v = raw.getItem(k); return v === null ? undefined : v; },
        set(t, k, v, r) { if (typeof k !== 'string') return Reflect.set(t, k, v); put(raw, k, v); return true; },
        has(t, k) { return own(t, k) ? k in t : raw.getItem(k) !== null; },
        deleteProperty(t, k) { if (typeof k !== 'string') return Reflect.deleteProperty(t, k); raw.removeItem(k); return true; },
        ownKeys(t) { return Array.from({ length: raw.length }, (_, i) => raw.key(i)).concat(Reflect.ownKeys(t)); },
        getOwnPropertyDescriptor(t, k) {
          if (typeof k !== 'string') return Reflect.getOwnPropertyDescriptor(t, k);
          const v = raw.getItem(k);
          return v === null ? undefined : { value: v, writable: true, enumerable: true, configurable: true };
        },
        defineProperty(t, k, d) { if (typeof k !== 'string') return Reflect.defineProperty(t, k, d); put(raw, k, d.value); return true; },
      });
      kept.set(s, raw);
      Object.defineProperty(global, name, { value: s, writable: false, enumerable: true, configurable: true });
    }
    Object.defineProperty(global, 'Storage', { value: Storage, writable: true, configurable: true });
  }

  // MediaError, for a media element's error (Reddit's player checks against it).
  if (typeof global.MediaError !== 'function') {
    class MediaError {
      constructor() { throw new TypeError('Illegal constructor'); }
    }
    for (const [k, v] of [['MEDIA_ERR_ABORTED', 1], ['MEDIA_ERR_NETWORK', 2], ['MEDIA_ERR_DECODE', 3], ['MEDIA_ERR_SRC_NOT_SUPPORTED', 4]]) {
      Object.defineProperty(MediaError, k, { value: v, enumerable: true });
      Object.defineProperty(MediaError.prototype, k, { value: v, enumerable: true });
    }
    Object.defineProperty(global, 'MediaError', { value: MediaError, writable: true, configurable: true });
  }

  // navigator.plugins and mimeTypes: empty, as there are none (Chartbeat walks them: its
  // script stopped on BBC and chosun.com).
  if (typeof navigator === 'object' && !('plugins' in navigator)) {
    const empty = (name) => {
      // (length on the prototype, as Chromium has it: for-in over a list sees only entries.)
      return Object.create({ item() { return null; }, namedItem() { return null; }, refresh() {}, [Symbol.iterator]: function* () {},
                             get length() { return 0; }, get [Symbol.toStringTag]() { return name; } });
    };
    const plugins = empty('PluginArray'), mimeTypes = empty('MimeTypeArray');
    Object.defineProperty(navigator, 'plugins', { get() { return plugins; }, configurable: true, enumerable: true });
    Object.defineProperty(navigator, 'mimeTypes', { get() { return mimeTypes; }, configurable: true, enumerable: true });
    if (!('pdfViewerEnabled' in navigator)) Object.defineProperty(navigator, 'pdfViewerEnabled', { value: false, configurable: true, enumerable: true });
  }

  // navigator.javaEnabled(): there's no Java (analytics still ask: Danawa).
  if (typeof navigator === 'object' && typeof navigator.javaEnabled !== 'function')
    // Game controllers: none told of yet, but there to ask (a game asked in each frame, and
    // stopped there).
    if (!('getGamepads' in navigator))
      Object.defineProperty(navigator, 'getGamepads', { value: { getGamepads() { return [null, null, null, null]; } }.getGamepads, writable: true, configurable: true });
    // What a sheet's rules are, for `instanceof` (they're plain objects, by their type).
    // A rule's own parts, read from its text: its declarations, and the rules in a group.
    const rule = CSSStyleSheet.prototype['[[rule]]'];
    if (rule) {
      const styles = new WeakMap(), inside = (r) => { const t = r.cssText.replace(/\/\*[^]*?\*\//g, ''), i = t.indexOf('{'); return i < 0 ? '' : t.slice(i + 1, t.lastIndexOf('}')); };
      const once = (r, make) => { let v = styles.get(r); if (!v) styles.set(r, v = make()); return v; };
      const condition = (r) => { const m = /^@[\w-]+\s*([^{]*)/.exec(r.cssText); return m ? m[1].trim() : ''; };
      const part = (name, types, get) => Object.defineProperty(rule, name, { get() { return types.includes(this.type) ? get(this) : undefined; }, configurable: true });
      Object.defineProperty(rule, 'selectorText', { get() { return this['[[selector]]']; }, set(v) {
        if (this.type !== 1) return;
        const t = this.cssText;
        this['[[selector]]'] = String(v).trim();
        say(this, this['[[selector]]'] + ' ' + t.slice(t.indexOf('{')));
      }, enumerable: true, configurable: true });
      // What's written to a rule changes its sheet; to one in a group (@media), the group's text.
      const groups = new WeakMap();   // a group's rules' sheet -> the group
      const head = (r) => { const i = r.cssText.indexOf('{'); return i < 0 ? r.cssText : r.cssText.slice(0, i).trim(); };
      const say = (r, text) => {
        const sheet = r['[[sheet]]'];
        Object.defineProperty(r, 'cssText', { value: text, enumerable: true, configurable: true });
        if (!sheet) return;
        sheet['[[setRule]]'](r, text);
        regroup(sheet);
      };
      const regroup = (sheet) => { const g = groups.get(sheet); if (g) say(g, head(g) + ' { ' + Array.from(sheet.cssRules, (x) => x.cssText).join(' ') + ' }'); };
      part('style', [1, 5, 6], (r) => once(r, () => {
        const e = document.createElement('i'), style = e.style, made = new Map();
        style.cssText = inside(r);
        const written = () => say(r, head(r) + ' { ' + style.cssText + ' }');
        return new Proxy(style, {
          get(t, k) {
            const v = Reflect.get(t, k, t);
            if (typeof v !== 'function' || k === 'constructor') return v;
            if (!made.has(k)) made.set(k, function (...a) { const was = t.cssText, got = v.apply(t, a); if (t.cssText !== was) written(); return got; });
            return made.get(k);
          },
          set(t, k, v) { const was = t.cssText; Reflect.set(t, k, v, t); if (t.cssText !== was) written(); return true; },
        });
      }));
      part('cssRules', [4, 7, 12], (r) => once(r, () => { const s = new CSSStyleSheet(); s.replaceSync(inside(r)); groups.set(s, r); return s; }).cssRules);
      for (const name of ['insertRule', 'deleteRule'])
        Object.defineProperty(rule, name, { value: { [name](...a) { const s = this.cssRules && styles.get(this); if (!s) throw new TypeError(name + " isn't a function of this rule"); const got = s[name](...a); regroup(s); return got; } }[name], writable: true, configurable: true });
      Object.defineProperty(rule, 'parentStyleSheet', { get() { let s = this['[[sheet]]'] ?? null; while (s && groups.has(s)) s = groups.get(s)['[[sheet]]'] ?? null; return s; }, configurable: true });
      Object.defineProperty(rule, 'parentRule', { get() { return groups.get(this['[[sheet]]']) ?? null; }, configurable: true });
      part('conditionText', [4, 12], condition);
      part('media', [4], (r) => ({ mediaText: condition(r), length: condition(r) ? condition(r).split(',').length : 0, toString() { return this.mediaText; } }));
      part('name', [7], condition);
    }
    for (const [name, type] of [['CSSRule', 0], ['CSSStyleRule', 1], ['CSSImportRule', 3], ['CSSMediaRule', 4], ['CSSFontFaceRule', 5], ['CSSPageRule', 6],
                                ['CSSKeyframesRule', 7], ['CSSNamespaceRule', 10], ['CSSSupportsRule', 12]]) {
      if (typeof global[name] === 'function') continue;
      const rule = { [name]: class { constructor() { throw new TypeError('Illegal constructor'); }
        static [Symbol.hasInstance](o) { return typeof o === 'object' && o !== null && typeof o.cssText === 'string' && typeof o.type === 'number' && (!type || o.type === type); } } }[name];
      Object.defineProperty(global, name, { value: rule, writable: true, configurable: true });
    }
    Object.defineProperty(navigator, 'javaEnabled', { value: function javaEnabled() { return false; }, writable: true, configurable: true });

  // navigator.serviceWorker: there, but no worker is ever registered or in control.
  if (typeof navigator === 'object' && !('serviceWorker' in navigator) && typeof EventTarget === 'function') {
    const sw = new (class ServiceWorkerContainer extends EventTarget {
      get controller() { return null; }
      get ready() { return new Promise(() => {}); }
      register() { return Promise.reject(new DOMException('service workers are not supported here', 'NotSupportedError')); }
      getRegistration() { return Promise.resolve(undefined); }
      getRegistrations() { return Promise.resolve([]); }
      startMessages() {}
    })();
    sw.oncontrollerchange = sw.onmessage = sw.onmessageerror = null;
    Object.defineProperty(navigator, 'serviceWorker', { value: sw, configurable: true, enumerable: true });
  }

  // navigator.mediaSession and MediaMetadata (Media Session): what a page says it's playing,
  // and its handlers for play, pause, seeking. Kept, not yet shown anywhere (the desktop's
  // media keys don't reach pages). chzzk.naver.com's live player sets handlers as it starts,
  // and stopped there without them.
  if (typeof navigator === 'object' && global.document && !('mediaSession' in navigator)) {
    const actions = ['play', 'pause', 'seekbackward', 'seekforward', 'previoustrack', 'nexttrack', 'skipad', 'stop', 'seekto',
                     'togglemicrophone', 'togglecamera', 'hangup', 'previousslide', 'nextslide', 'enterpictureinpicture', 'voiceactivity'];
    const states = ['none', 'paused', 'playing'];
    const meta = new WeakMap();
    class MediaMetadata {
      constructor(init = {}) {
        if (init === null || (typeof init !== 'object' && init !== undefined)) throw new TypeError("Failed to construct 'MediaMetadata': The provided value is not of type 'MediaMetadataInit'.");
        init = init || {};
        meta.set(this, { title: String(init.title ?? ''), artist: String(init.artist ?? ''), album: String(init.album ?? ''),
                         artwork: Object.freeze([...(init.artwork || [])].map((a) => Object.freeze({ src: new URL(String(a.src), document.baseURI).href,
                                                                                                       sizes: String(a.sizes ?? ''), type: String(a.type ?? '') }))) });
      }
      get title() { return meta.get(this).title; } set title(v) { meta.get(this).title = String(v); }
      get artist() { return meta.get(this).artist; } set artist(v) { meta.get(this).artist = String(v); }
      get album() { return meta.get(this).album; } set album(v) { meta.get(this).album = String(v); }
      get artwork() { return meta.get(this).artwork; }
      set artwork(v) { meta.get(this).artwork = Object.freeze([...v].map((a) => Object.freeze({ src: new URL(String(a.src), document.baseURI).href, sizes: String(a.sizes ?? ''), type: String(a.type ?? '') }))); }
      get [Symbol.toStringTag]() { return 'MediaMetadata'; }
    }
    let metadata = null, playbackState = 'none';
    const handlers = new Map();
    class MediaSession {
      constructor() { throw new TypeError('Illegal constructor'); }
      get metadata() { return metadata; }
      set metadata(v) {
        if (v !== null && !(v instanceof MediaMetadata)) throw new TypeError("Failed to set the 'metadata' property on 'MediaSession': The provided value is not of type 'MediaMetadata'.");
        metadata = v;
      }
      get playbackState() { return playbackState; }
      set playbackState(v) { if (states.includes(String(v))) playbackState = String(v); }
      setActionHandler(action, handler) {
        action = String(action);
        if (!actions.includes(action)) throw new TypeError("Failed to execute 'setActionHandler' on 'MediaSession': The provided value '" + action + "' is not a valid enum value of type MediaSessionAction.");
        if (handler === null || handler === undefined) handlers.delete(action);
        else if (typeof handler !== 'function') throw new TypeError("Failed to execute 'setActionHandler' on 'MediaSession': The callback provided as parameter 2 is not a function.");
        else handlers.set(action, handler);
      }
      setPositionState(state) {
        if (state === undefined || state === null) return;
        const duration = Number(state.duration), position = state.position === undefined ? 0 : Number(state.position), rate = state.playbackRate === undefined ? 1 : Number(state.playbackRate);
        if (!(duration >= 0)) throw new TypeError("Failed to execute 'setPositionState' on 'MediaSession': The provided duration cannot be negative.");
        if (!(position >= 0) || position > duration) throw new TypeError("Failed to execute 'setPositionState' on 'MediaSession': The provided position cannot be negative or greater than duration.");
        if (rate === 0 || Number.isNaN(rate)) throw new TypeError("Failed to execute 'setPositionState' on 'MediaSession': The provided playbackRate cannot be equal to 0.");
      }
      setMicrophoneActive() { return Promise.resolve(); }
      setCameraActive() { return Promise.resolve(); }
      get [Symbol.toStringTag]() { return 'MediaSession'; }
    }
    const session = Object.create(MediaSession.prototype);
    // navigator.permissions: what a page may do here, for one that asks before it does (or
    // that asks and never looks whether it can). There's nobody to ask later: it's settled.
    const ours = Symbol('ours');
    class PermissionStatus extends EventTarget {
      constructor(key, name, state) { if (key !== ours) throw new TypeError('Illegal constructor'); super(); this._of = [name, state]; this.onchange = null; }
      get name() { return this._of[0]; }
      get state() { return this._of[1]; }
    }
    class Permissions {
      constructor(key) { if (key !== ours) throw new TypeError('Illegal constructor'); }
      async query(what) {
        if (what === null || typeof what !== 'object' || what.name === undefined) throw new TypeError("Failed to execute 'query' on 'Permissions': Required member is undefined.");
        const name = String(what.name);
        const can = { 'clipboard-write': 'granted', 'clipboard-read': 'prompt', accelerometer: 'denied', 'background-fetch': 'denied', 'background-sync': 'denied', camera: 'denied', 'display-capture': 'denied',
                      geolocation: 'denied', gyroscope: 'denied', 'idle-detection': 'denied', 'local-fonts': 'denied', magnetometer: 'denied', microphone: 'denied', midi: 'denied', notifications: 'denied',
                      'payment-handler': 'denied', 'persistent-storage': 'denied', push: 'denied', 'screen-wake-lock': 'denied', 'storage-access': 'granted', 'window-management': 'denied' };
        if (!Object.hasOwn(can, name)) throw new TypeError("Failed to execute 'query' on 'Permissions': The provided value '" + name + "' is not a valid enum value of type PermissionName.");
        return new PermissionStatus(ours, name, can[name]);
      }
    }
    // navigator.storage: how much there is (as much as is kept for an address, about).
    class StorageManager {
      constructor(key) { if (key !== ours) throw new TypeError('Illegal constructor'); }
      async estimate() {
        let usage = 0;
        try { for (const [k, v] of Object.entries(global.localStorage || {})) usage += 2 * (k.length + v.length); } catch (e) {}
        return { quota: 2 ** 30, usage, usageDetails: {} };
      }
      async persist() { return false; }
      async persisted() { return false; }
    }
    // scheduler: tasks by how soon they're wanted, each its own; yield() goes on before those not begun.
    const levels = ['user-blocking', 'user-visible', 'background'], waiting = [[], [], [], [], [], []];
    const soon = (level, first, run) => {
      const job = { run };
      waiting[2 * level + (first ? 0 : 1)].push(job);
      (level === 2 ? whenIdle : queueTask)(() => { for (const q of waiting) if (q.length) { q.shift().run(); return; } });
      return job;
    };
    const levelOf = (o, signal) => { const p = o.priority ?? signal?.priority ?? 'user-visible', at = levels.indexOf(p); if (at < 0) throw new TypeError("The provided value '" + p + "' is not a valid enum value of type TaskPriority."); return at; };
    let within = 1;   // the running task's level
    class Scheduler {
      constructor(key) { if (key !== ours) throw new TypeError('Illegal constructor'); }
      postTask(callback, o = {}) {
        return new Promise((ok, no) => {
          if (typeof callback !== 'function') throw new TypeError("Failed to execute 'postTask' on 'Scheduler': parameter 1 is not of type 'Function'.");
          const { signal } = o, level = levelOf(o, signal), delay = Number(o.delay) || 0;
          if (signal?.aborted) { no(signal.reason); return; }
          let over = false, timer = 0;
          const stop = () => { if (over) return; over = true; clearTimeout(timer); no(signal.reason); };
          signal?.addEventListener('abort', stop, { once: true });
          const queue = () => soon(level, false, () => {
            if (over) return;
            over = true;
            signal?.removeEventListener('abort', stop);
            const was = within;
            within = level;
            try { ok(callback()); } catch (e) { no(e); } finally { within = was; }
          });
          if (delay > 0) timer = setTimeout(queue, delay); else queue();
        });
      }
      yield() { const level = within; return new Promise((ok) => soon(level, true, ok)); }
    }
    class TaskController extends AbortController {
      constructor(o = {}) { super(); const at = levelOf(o); Object.defineProperty(this.signal, 'priority', { value: levels[at], configurable: true }); }
      setPriority(p) { const at = levelOf({ priority: p }); Object.defineProperty(this.signal, 'priority', { value: levels[at], configurable: true }); this.signal.dispatchEvent(new Event('prioritychange')); }
    }
    for (const [name, C] of Object.entries({ Permissions, PermissionStatus, StorageManager, Scheduler, TaskController })) {
      Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
      Object.defineProperty(global, name, { value: C, writable: true, configurable: true });
    }
    for (const [name, value] of [['permissions', new Permissions(ours)], ['storage', new StorageManager(ours)]])
      if (!(name in navigator)) Object.defineProperty(navigator, name, { get() { return value; }, configurable: true, enumerable: true });
    // cookieStore: document.cookie, a cookie at a time.
    if (global.isSecureContext && typeof document === 'object') {
      const jar = () => document.cookie.split('; ').filter(Boolean).map((c) => { const at = c.indexOf('='); return { name: at < 0 ? '' : c.slice(0, at), value: c.slice(at + 1) }; });
      const nameOf = (o, what) => {
        if (o !== null && typeof o === 'object') { if (o.name === undefined && o.url === undefined) throw new TypeError(`Failed to execute '${what}' on 'CookieStore': CookieStoreGetOptions must not be empty`); return o.name === undefined ? undefined : String(o.name); }
        return String(o);
      };
      class CookieChangeEvent extends Event {
        constructor(type, o = {}) { super(type, o); Object.defineProperties(this, { changed: { value: Object.freeze([...(o.changed || [])]), enumerable: true }, deleted: { value: Object.freeze([...(o.deleted || [])]), enumerable: true } }); }
      }
      class CookieStore extends EventTarget {
        #heard = null;
        constructor(key) { if (key !== ours) throw new TypeError('Illegal constructor'); super(); }
        async get(o) { if (!arguments.length) throw new TypeError("Failed to execute 'get' on 'CookieStore': 1 argument required, but only 0 present."); return (await this.getAll(o))[0] ?? null; }
        async getAll(o) { const n = o === undefined ? undefined : nameOf(o, 'getAll'); return jar().filter((c) => n === undefined || c.name === n); }
        async set(o, value) {
          const c = o !== null && typeof o === 'object' ? o : { name: o, value };
          if (c.name === undefined || c.value === undefined) throw new TypeError("Failed to execute 'set' on 'CookieStore': required member is undefined.");
          const n = String(c.name), v = String(c.value), path = c.path === undefined ? '/' : String(c.path), bad = /[;\x00-\x08\x0a-\x1f\x7f]/;
          if (bad.test(n + v + path + (c.domain ?? '')) || n.includes('=') || (!n && (!v || v.includes('=')))) throw new TypeError("Failed to execute 'set' on 'CookieStore': Cookie name or value contains invalid characters.");
          const until = c.expires === undefined || c.expires === null ? null : Number(c.expires), site = c.sameSite === undefined ? 'strict' : String(c.sameSite);
          document.cookie = (n ? n + '=' : '') + v + '; path=' + path + (c.domain ? '; domain=' + c.domain : '') + (until === null ? '' : '; expires=' + new Date(until).toUTCString()) +
              '; samesite=' + site + (location.protocol === 'https:' ? '; secure' : '') + (c.partitioned ? '; partitioned' : '');
          const gone = until !== null && until <= Date.now(), one = { name: n, value: gone ? undefined : v };
          queueTask(() => this.dispatchEvent(new CookieChangeEvent('change', gone ? { deleted: [one] } : { changed: [one] })));
        }
        async delete(o) {
          const c = o !== null && typeof o === 'object' ? o : { name: o };
          await this.set({ name: c.name, value: 'x', path: c.path, domain: c.domain, expires: 0 });
        }
        get onchange() { return this.#heard; }
        set onchange(f) {
          if (this.#heard) this.removeEventListener('change', this.#heard);
          this.#heard = typeof f === 'function' ? f : null;
          if (this.#heard) this.addEventListener('change', this.#heard);
        }
      }
      for (const [name, value] of [['cookieStore', new CookieStore(ours)], ['CookieStore', CookieStore], ['CookieChangeEvent', CookieChangeEvent]])
        Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: name === 'cookieStore' });
    }
    // Chromium's own: only what isn't seen is scrolled to, to the middle unless told not to.
    if (typeof Element === 'function')
      Object.defineProperty(Element.prototype, 'scrollIntoViewIfNeeded', { value: { scrollIntoViewIfNeeded(centre = true) {
        const r = this.getBoundingClientRect(), out = (b) => r.top < b.top - 0.5 || r.bottom > b.bottom + 0.5 || r.left < b.left - 0.5 || r.right > b.right + 0.5;
        let needed = out({ top: 0, left: 0, right: innerWidth, bottom: innerHeight });
        for (let n = this.parentElement; n && !needed; n = n.parentElement)
          if (n !== document.body && n !== document.documentElement && (n.scrollHeight > n.clientHeight || n.scrollWidth > n.clientWidth) && getComputedStyle(n).overflow !== 'visible') needed = out(n.getBoundingClientRect());
        if (needed) this.scrollIntoView({ block: centre ? 'center' : 'nearest', inline: centre ? 'center' : 'nearest', behavior: 'instant' });
      } }.scrollIntoViewIfNeeded, writable: true, configurable: true, enumerable: true });
    Object.defineProperty(global, 'scheduler', { value: new Scheduler(ours), writable: true, configurable: true, enumerable: true });
    Object.defineProperty(navigator, 'mediaSession', { get() { return session; }, configurable: true, enumerable: true });
    for (const [name, value] of [['MediaSession', MediaSession], ['MediaMetadata', MediaMetadata]])
      Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });
  }

  // .text: a script's, a link's and a title's text (Bing runs its type="text/rms" blocks
  // from it).
  for (const name of ['HTMLScriptElement', 'HTMLAnchorElement', 'HTMLTitleElement'])
    if (typeof global[name] === 'function' && !Object.getOwnPropertyDescriptor(global[name].prototype, 'text'))
      Object.defineProperty(global[name].prototype, 'text', {
        get() { return this.textContent; }, set(v) { this.textContent = String(v); }, configurable: true, enumerable: true,
      });

  // An <iframe>'s window, as a cross-origin one looks from outside: we don't run what's
  // inside, so messages to it go nowhere, but scripts that post to it carry on.
  const framePost = global.__xwebFramePost, parentPost = global.__xwebParentPost, frameScope = global.__xwebFrameScope;
  const siblingNames = global.__xwebSiblingNames, siblingPost = global.__xwebSiblingPost;
  delete global.__xwebSiblingNames;
  delete global.__xwebSiblingPost;
  delete global.__xwebFrameScope;
  delete global.__xwebFramePost;
  delete global.__xwebParentPost;
  if (typeof HTMLIFrameElement === 'function') {
    const frames = new WeakMap(), heard = new WeakMap();
    Object.defineProperty(HTMLIFrameElement.prototype, 'contentWindow', {
      get() {
        if (!this.isConnected) return null;
        let w = frames.get(this);
        if (!w) {
          const frame = this;
          // What it doesn't have of its own comes from this window: scripts take
          // constructors from a frame's (rrweb's contentWindow.Element.prototype, a clean
          // Array or fetch), and there's only the one realm to give them.
          const events = new EventTarget();   // (a blank frame's window's listeners)
          heard.set(frame, events);
          const own = {
            postMessage(data, targetOrigin, transfer) {
              let target = targetOrigin && typeof targetOrigin === 'object' ? targetOrigin.targetOrigin : targetOrigin;
              target = target === undefined ? '/' : String(target);
              const ports = portsOf(transfer || targetOrigin);
              if (blank(frame)) {
                // Its scripts run here, and it's of this page's origin.
                if (target !== '*' && target !== '/' && new URL(target).origin !== location.origin) return;
                const now = ports.map(movePort), copy = cloneWith(data, ports, now);
                queueTask(() => {
                  const e = new MessageEvent('message', { data: copy, origin: location.origin, source: global, lastEventId: '', ports: now });
                  events.dispatchEvent(e);
                  const on = Object.getOwnPropertyDescriptor(w, 'onmessage');
                  if (on && typeof on.value === 'function') try { on.value.call(w, e); } catch (x) { reportError(x); }
                });
                return;
              }
              if (typeof framePost !== 'function') return;
              framePost(frame, wire.encode(data, ports), target === '/' ? location.origin : target, ports.map(sendPort));
            },
            focus() {}, blur() {}, close() {},
            addEventListener(...a) { events.addEventListener(...a); }, removeEventListener(...a) { events.removeEventListener(...a); },
            dispatchEvent(e) { return events.dispatchEvent(e); },
            get closed() { return !frame.isConnected; },
            get parent() { return global; }, get top() { return global; }, get opener() { return null; },
            get frames() { return w; }, get self() { return w; }, get window() { return w; }, get globalThis() { return w; }, length: 0,
            get location() { return frameLocation(frame); }, set location(v) { frameLocation(frame).assign(v); },
            get document() { return frameDocument(frame); },
            getSelection() { return frameDocument(frame)?.getSelection() ?? null; },
            // (Its own page's scrolling, not this one's.)
            scrollTo(...a) { frameDocument(frame)?.documentElement?.scrollTo(...a); }, scroll(...a) { this.scrollTo(...a); },
            scrollBy(...a) { frameDocument(frame)?.documentElement?.scrollBy(...a); },
            get scrollY() { return frameDocument(frame)?.documentElement?.scrollTop ?? 0; }, get pageYOffset() { return w.scrollY; },
            get scrollX() { return frameDocument(frame)?.documentElement?.scrollLeft ?? 0; }, get pageXOffset() { return w.scrollX; },
            get innerWidth() { return frame.clientWidth; }, get innerHeight() { return frame.clientHeight; },
            get frameElement() { return frame; },
          };
          w = Object.create(global);
          for (const k of Reflect.ownKeys(own)) Object.defineProperty(w, k, Object.getOwnPropertyDescriptor(own, k));
          frames.set(this, w);
        }
        return w;
      },
      configurable: true, enumerable: true,
    });
    // Its document, when nothing's loaded in it (no src, or about:blank): a blank one of
    // its own, which pages write into (a webmail's message, chosun.com's loader:
    // contentWindow.document.open()/write()). What it comes to is shown in the frame, and
    // the scripts put in it run with its window as their global (ad tags write theirs
    // into one), reaching this page's as a same-origin frame's do.
    const docs = new WeakMap(), locations = new WeakMap(), opened = new WeakSet();
    // Its location: the frame's src, or about:blank (the page's own URL once its document
    // has been written, as document.open() makes it). Going somewhere through it loads
    // that in the frame, never in this page (YouTube's live chat replaced its frame's
    // location, and the whole tab went to the chat).
    const frameLocation = (frame) => {
      let l = locations.get(frame);
      if (!l) {
        const at = () => {
          if (blank(frame)) return opened.has(frame) ? location : new URL('about:blank');
          try { return new URL(frame.src, location.href); } catch { return new URL('about:blank'); }
        };
        const go = (url) => {
          let to;
          try { to = new URL(String(url), at().href === 'about:blank' ? location.href : at().href); } catch { throw domException('Invalid URL', 'SyntaxError'); }
          if (to.protocol === 'javascript:') return;
          docs.delete(frame); opened.delete(frame);
          frame.setAttribute('src', to.href);
        };
        l = { assign(u) { go(u); }, replace(u) { go(u); }, reload() { if (!blank(frame)) go(at().href); }, toString() { return this.href; } };
        for (const k of ['href', 'protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash', 'origin'])
          Object.defineProperty(l, k, {
            get() { return String(at()[k]); },
            set(v) {
              if (k === 'origin') return;
              if (k === 'href') return go(v);
              const u = new URL(at().href === 'about:blank' ? location.href : at().href);
              u[k] = String(v);
              go(u.href);
            },
            enumerable: true, configurable: true,
          });
        locations.set(frame, l);
      }
      return l;
    };
    const blank = frame => { const s = frame.getAttribute('src'); return !frame.hasAttribute('srcdoc') && (!s || s === 'about:blank'); };
    const frameDocument = (frame) => {
      if (!frame.isConnected) return null;
      let d = docs.get(frame);
      if (!d && typeof DOMParser === 'function') {
        d = new DOMParser().parseFromString('<!doctype html><html><head></head><body></body></html>', 'text/html');
        let written = null;
        // What's been written, made the document (at close(), or once the script that
        // wrote it is done).
        const commit = () => {
          if (written === null) return;
          const parsed = new DOMParser().parseFromString(written, 'text/html');
          written = null;
          if (d.documentElement) d.replaceChild(parsed.documentElement, d.documentElement);
          else d.appendChild(parsed.documentElement);
        };
        const methods = {
          open() { opened.add(frame); written = ''; return this; },
          close() { commit(); },
          write(...parts) { opened.add(frame); if (written === null) written = ''; written += parts.join(''); queueMicrotask(commit); },
          writeln(...parts) { this.write(...parts, '\n'); },
        };
        for (const k of Object.keys(methods)) Object.defineProperty(d, k, { value: methods[k], writable: true, configurable: true });
        // Its location is the frame's, not this page's (which every document would have
        // from Document.prototype).
        Object.defineProperty(d, 'location', { get() { return frameLocation(frame); }, set(v) { frameLocation(frame).assign(v); }, configurable: true });
        if (blank(frame) && typeof frameScope === 'function') {
          const w = frame.contentWindow;
          frameScope(d, w, frame, heard.get(frame));
        }
        docs.set(frame, d);
      }
      return d || null;
    };
    Object.defineProperty(HTMLIFrameElement.prototype, 'contentDocument', { get() { return frameDocument(this); }, configurable: true, enumerable: true });
  }

  // Window: the global object's interface (window instanceof Window, Window.prototype).
  if (typeof global.Window !== 'function' && typeof EventTarget === 'function') {
    // An element's id (or an <iframe>, <form>, <img>, <embed> or <object>'s name) is a
    // global, unless something else is one by that name: old pages say `menu.style`.
    const base = EventTarget.prototype;
    const kNamed = 'iframe[name="N"],form[name="N"],img[name="N"],embed[name="N"],object[name="N"]';
    const ever = global.__xwebEverNamed;
    delete global.__xwebEverNamed;
    if (ever) everNamed = ever;
    const named = (k) => {
      if (typeof k !== 'string' || k === '' || !ever(k) || typeof document === 'undefined' || !document.getElementById) return undefined;
      const byId = document.getElementById(k);
      if (byId) return byId;
      if (!/^[A-Za-z][\w-]*$/.test(k)) return undefined;
      const e = document.querySelector(kNamed.replaceAll('N', k));
      return e ? (e.tagName === 'IFRAME' ? e.contentWindow : e) : undefined;
    };
    const names = new Proxy(Object.create(base), {
      has(t, k) { return Reflect.has(t, k) || named(k) !== undefined; },
      get(t, k, r) { if (Reflect.has(t, k)) return Reflect.get(t, k, r); return named(k); },
      getOwnPropertyDescriptor() { return undefined; },
      ownKeys() { return []; },
    });
    const proto = Object.create(names);
    function Window() { throw new TypeError('Illegal constructor'); }
    Object.defineProperty(Window, 'prototype', { value: proto, writable: false });
    Object.defineProperty(proto, 'constructor', { value: Window, writable: true, configurable: true });
    Object.defineProperty(proto, Symbol.toStringTag, { value: 'Window', configurable: true });
    try { if (Object.getPrototypeOf(global) === Object.prototype) Object.setPrototypeOf(global, proto); } catch (e) {}
    Object.defineProperty(global, 'Window', { value: Window, writable: true, configurable: true });
  }

  // Intl, in English (US) whatever locale is asked for: the formats pages show dates,
  // numbers and lists in, without the full locale data.
  const Intl = {};
  {
    const locale = 'en-US';
    const resolved = l => locale;
    const pad2 = n => String(n).padStart(2, '0');
    const groupDigits = s => s.replace(/\B(?=(\d{3})+(?!\d))/g, ',');
    class NumberFormat {
      constructor(locales, o = {}) {
        this._o = { style: o.style || 'decimal', currency: (o.currency || 'USD').toUpperCase(), currencyDisplay: o.currencyDisplay || 'symbol',
          notation: o.notation || 'standard', compactDisplay: o.compactDisplay || 'short', useGrouping: o.useGrouping !== false,
          unit: o.unit, unitDisplay: o.unitDisplay || 'short', signDisplay: o.signDisplay || 'auto' };
        const asked = String([].concat(locales || [])[0] || (typeof navigator === 'object' && navigator && navigator.language) || locale);
        this._l = asked;
        Object.defineProperty(this, '_ko', { value: /^ko\b/i.test(asked) });
        Object.defineProperty(this, '_marks', { value: /^(de|it|es|pt|nl|id|tr|da|el|vi)\b(?!-(CH|LI|MX|US))/i.test(asked) ? ['.', ','] : /^(fr|ru|uk|pl|cs|sk|sv|nb|no|fi|bg|hu)\b(?!-CH)/i.test(asked) ? ['\u00A0', ','] : null });
        const cur = this._o.style === 'currency' && o.notation !== 'compact';
        // (Money without a smaller coin: won, yen.)
        const coins = !cur ? 0 : /^(KRW|JPY|VND|CLP|ISK|PYG|UGX|XAF|XOF|XPF|RWF|KMF|GNF|DJF|BIF|VUV)$/.test(this._o.currency) ? 0 : /^(KWD|BHD|OMR|JOD|TND|IQD|LYD)$/.test(this._o.currency) ? 3 : 2;
        this._min = o.minimumFractionDigits ?? (cur ? Math.min(coins, o.maximumFractionDigits ?? coins) : 0);
        this._max = Math.max(this._min, o.maximumFractionDigits ?? (cur ? coins : this._o.style === 'percent' ? 0 : 3));
        Object.defineProperty(this, '_digits', { value: o.maximumFractionDigits !== undefined || o.minimumFractionDigits !== undefined });
        if (o.maximumSignificantDigits) this._sig = o.maximumSignificantDigits;
      }
      format(n) { return this._marks ? this.formatToParts(n).map((p) => p.value).join('') : this._text(n); }
      _text(n) {
        n = Number(n);
        if (Number.isNaN(n)) return 'NaN';
        const o = this._o;
        let suffix = '', prefix = '';
        if (o.style === 'percent') n *= 100;
        if (o.notation === 'compact') {
          const units = this._ko ? [[1e12, '조', '조'], [1e8, '억', '억'], [1e4, '만', '만'], [1e3, '천', '천']] : [[1e12, 'T', ' trillion'], [1e9, 'B', ' billion'], [1e6, 'M', ' million'], [1e3, 'K', ' thousand']];
          // Two digits, or all of a whole number's, unless it's said how many ("12K", "1.2K");
          // and what that makes a thousand of has the next unit ("1M", not "1000K").
          const round = (x) => this._sig || this._digits ? x : Math.abs(x) < 9.95 ? Math.round(x * 10) / 10 : Math.round(x);
          let i = units.findIndex(([v]) => Math.abs(n) >= v);
          if (i < 0) i = units.length;
          const of = (k) => k < units.length ? units[k][0] : 1;
          if (i > 0 && Math.abs(round(n / of(i))) * of(i) >= of(i - 1)) --i;
          if (i < units.length) suffix = units[i][o.compactDisplay === 'long' ? 2 : 1];
          n = round(n / of(i));
        }
        const neg = n < 0 || Object.is(n, -0) && o.signDisplay === 'negative';
        n = Math.abs(n);
        let text;
        if (!Number.isFinite(n)) text = '∞';
        else if (this._sig) text = String(Number(n.toPrecision(this._sig)));
        else {
          text = n.toFixed(this._max);
          if (text.includes('.')) { text = text.replace(/0+$/, ''); const dot = text.indexOf('.'); const have = dot < 0 ? 0 : text.length - dot - 1; if (have < this._min) text = (dot < 0 ? text + '.' : text) + '0'.repeat(this._min - have); if (text.endsWith('.')) text = text.slice(0, -1); }
        }
        const [int, frac] = text.split('.');
        text = (o.useGrouping && (o.notation !== 'compact' || int.length > 4) ? groupDigits(int) : int) + (frac ? '.' + frac : '');
        if (o.style === 'percent') suffix += '%';
        if (o.style === 'currency') {
          const symbols = { USD: '$', EUR: '€', GBP: '£', JPY: '¥', KRW: '₩', CNY: 'CN¥', INR: '₹', CAD: 'CA$', AUD: 'A$' };
          prefix = o.currencyDisplay === 'code' ? o.currency + ' ' : symbols[o.currency] || o.currency + ' ';
        }
        if (o.style === 'unit' && o.unit) {
          const short = { kilometer: 'km', meter: 'm', centimeter: 'cm', millimeter: 'mm', mile: 'mi', foot: 'ft', inch: 'in', yard: 'yd', kilogram: 'kg', gram: 'g', pound: 'lb', ounce: 'oz',
            liter: 'L', milliliter: 'mL', byte: 'byte', kilobyte: 'kB', megabyte: 'MB', gigabyte: 'GB', terabyte: 'TB', hour: 'hr', minute: 'min', second: 'sec', millisecond: 'ms',
            'kilometer-per-hour': 'km/h', 'mile-per-hour': 'mph', 'meter-per-second': 'm/s', percent: '%', celsius: '°C', fahrenheit: '°F' }[o.unit];
          suffix += o.unitDisplay === 'long' || !short ? ' ' + o.unit + (n === 1 || o.unitDisplay !== 'long' ? '' : 's') : (/^[%°]/.test(short) || o.unitDisplay === 'narrow' ? '' : ' ') + short;
        }
        const sign = neg ? '-' : (o.signDisplay === 'always' || (o.signDisplay === 'exceptZero' && n !== 0)) ? '+' : '';
        return sign + prefix + text + suffix;
      }
      // The same, piece by piece (shops make the won sign or the decimals smaller).
      formatRange(a, b) {
        const x = this.format(a), y = this.format(b);
        return x === y ? '~' + x : x + (/^ko\b/i.test(String(this._l ?? '')) ? '~' : /^[-\d.,]+$/.test(x) ? '–' : ' – ') + y;
      }
      formatToParts(n) {
        const m = /^([-+]?)([^\d∞]*)([\d,]+|∞|NaN)(?:\.(\d+))?([^]*)$/.exec(this._text(n)), parts = [], put = (type, value) => { if (value) parts.push({ type, value }); };
        if (!m) return [{ type: 'nan', value: 'NaN' }];
        put(m[1] === '-' ? 'minusSign' : 'plusSign', m[1]);
        const sign = m[2].trimEnd(), unit = m[5].trimStart(), kind = this._o;
        put('currency', sign);
        put('literal', m[2].slice(sign.length));
        if (m[3] === '∞') put('infinity', m[3]); else m[3].split(',').forEach((g, i) => { if (i) put('group', ','); put('integer', g); });
        if (m[4]) { put('decimal', '.'); put('fraction', m[4]); }
        put('literal', m[5].slice(0, m[5].length - unit.length));
        put(kind.style === 'percent' ? 'percentSign' : kind.style === 'unit' ? 'unit' : 'compact', unit);
        if (!this._marks) return parts;
        // 1.234,50 €: other marks, and the currency's sign last.
        const [group, decimal] = this._marks, currency = parts.findIndex((p) => p.type === 'currency');
        for (const p of parts) { if (p.type === 'group') p.value = group; else if (p.type === 'decimal') p.value = decimal; }
        if (currency >= 0) {
          const [c] = parts.splice(currency, 1);
          if (parts[currency]?.type === 'literal') parts.splice(currency, 1);
          parts.push({ type: 'literal', value: '\u00A0' }, c);
        }
        return parts;
      }
      resolvedOptions() { return { locale, numberingSystem: 'latn', ...this._o, minimumFractionDigits: this._min, maximumFractionDigits: this._max }; }
      static supportedLocalesOf(l) { return [].concat(l || []).length ? [locale] : []; }
    }
    const monthsLong = ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'];
    const daysLong = ['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday'];
    // Time zones, without the zone database (the sandbox can't read one): fixed offsets,
    // and the US, EU, Australian and New Zealand daylight-saving rules, for the zones most
    // pages name. In minutes east of UTC; null for one we don't know (then local time).
    const nthSunday = (y, m, n) => { const first = new Date(Date.UTC(y, m, 1)).getUTCDay(); return 1 + (7 - first) % 7 + 7 * (n - 1); };
    const lastSunday = (y, m) => { const last = new Date(Date.UTC(y, m + 1, 0)); return last.getUTCDate() - last.getUTCDay(); };
    const zones = {
      utc: [0], gmt: [0], 'etc/utc': [0], 'etc/gmt': [0], 'asia/seoul': [540], 'asia/tokyo': [540], 'asia/shanghai': [480],
      'asia/hong_kong': [480], 'asia/taipei': [480], 'asia/singapore': [480], 'asia/manila': [480], 'asia/kolkata': [330],
      'asia/calcutta': [330], 'asia/dubai': [240], 'asia/bangkok': [420], 'asia/jakarta': [420], 'asia/ho_chi_minh': [420],
      'america/phoenix': [-420], 'pacific/honolulu': [-600], 'america/sao_paulo': [-180], 'america/mexico_city': [-360],
      'australia/brisbane': [600], 'australia/perth': [480],
      'america/new_york': [-300, 'us'], 'america/detroit': [-300, 'us'], 'america/toronto': [-300, 'us'], 'america/chicago': [-360, 'us'],
      'america/denver': [-420, 'us'], 'america/los_angeles': [-480, 'us'], 'america/vancouver': [-480, 'us'], 'america/anchorage': [-540, 'us'],
      'europe/london': [0, 'eu'], 'europe/dublin': [0, 'eu'], 'europe/lisbon': [0, 'eu'],
      'europe/paris': [60, 'eu'], 'europe/berlin': [60, 'eu'], 'europe/madrid': [60, 'eu'], 'europe/rome': [60, 'eu'], 'europe/amsterdam': [60, 'eu'],
      'europe/brussels': [60, 'eu'], 'europe/vienna': [60, 'eu'], 'europe/stockholm': [60, 'eu'], 'europe/oslo': [60, 'eu'],
      'europe/copenhagen': [60, 'eu'], 'europe/warsaw': [60, 'eu'], 'europe/prague': [60, 'eu'], 'europe/zurich': [60, 'eu'],
      'europe/athens': [120, 'eu'], 'europe/helsinki': [120, 'eu'], 'europe/kiev': [120, 'eu'], 'europe/kyiv': [120, 'eu'], 'europe/bucharest': [120, 'eu'],
      'australia/sydney': [600, 'au'], 'australia/melbourne': [600, 'au'], 'australia/canberra': [600, 'au'], 'australia/hobart': [600, 'au'],
      'australia/adelaide': [570, 'au'], 'pacific/auckland': [720, 'nz'],
    };
    const usNames = { '-300': ['EST', 'EDT'], '-360': ['CST', 'CDT'], '-420': ['MST', 'MDT'], '-480': ['PST', 'PDT'], '-540': ['AKST', 'AKDT'] };
    const zoneInfo = (tz, t) => {
      if (tz === undefined || tz === null) return null;
      const name = String(tz).toLowerCase();
      const off = /^([+-])(\d\d):?(\d\d)$/.exec(name);
      if (off) return { offset: (off[1] === '-' ? -1 : 1) * (Number(off[2]) * 60 + Number(off[3])), dst: false };
      const etc = /^etc\/gmt([+-]\d{1,2})$/.exec(name);
      if (etc) return { offset: -Number(etc[1]) * 60, dst: false };
      const z = zones[name];
      if (!z) return null;
      const [std, rule] = z;
      if (!rule) return { offset: std, dst: false };
      const y = new Date(t + std * 60000).getUTCFullYear();
      let start, end;   // in UTC milliseconds
      if (rule === 'us') { start = Date.UTC(y, 2, nthSunday(y, 2, 2), 2) - std * 60000; end = Date.UTC(y, 10, nthSunday(y, 10, 1), 2) - (std + 60) * 60000; }
      else if (rule === 'eu') { start = Date.UTC(y, 2, lastSunday(y, 2), 1); end = Date.UTC(y, 9, lastSunday(y, 9), 1); }
      else if (rule === 'au') { end = Date.UTC(y, 3, nthSunday(y, 3, 1), 3) - (std + 60) * 60000; start = Date.UTC(y, 9, nthSunday(y, 9, 1), 2) - std * 60000; }
      else { end = Date.UTC(y, 3, nthSunday(y, 3, 1), 3) - (std + 60) * 60000; start = Date.UTC(y, 8, lastSunday(y, 8), 2) - std * 60000; }
      const dst = start < end ? (t >= start && t < end) : (t >= start || t < end);   // southern summers span the new year
      return { offset: std + (dst ? 60 : 0), dst, std };
    };
    const localZoneName = () => {
      const named = typeof global.__xwebLocalZone === 'string' ? global.__xwebLocalZone : '';
      // Only a name that says the same as the dates do (a zone the table knows, at today's offset).
      const z = named && zoneInfo(named, Date.now());
      if (z && z.offset === -new Date().getTimezoneOffset()) return named;
      return new Date().getTimezoneOffset() === 0 ? 'UTC' : (named || 'UTC');
    };
    const zoneName = (info) => {
      if (!info) return null;
      if (usNames[info.std] && info.std !== undefined) return usNames[info.std][info.dst ? 1 : 0];
      if (!info.offset) return 'UTC';
      const h = Math.trunc(Math.abs(info.offset) / 60), m = Math.abs(info.offset) % 60;
      return 'GMT' + (info.offset < 0 ? '-' : '+') + h + (m ? ':' + pad2(m) : '');
    };
    // Korean, when it's asked for (a Korean page's own dates: yna.co.kr's "2026.11.28 (토)"),
    // as Chrome writes them; anything else in English.
    const korean = locales => { const first = [].concat(locales === undefined || locales === null ? [] : locales)[0]; return first !== undefined && /^ko(?:[-_]|$)/i.test(String(first)); };
    const koDays = ['일', '월', '화', '수', '목', '금', '토'];
    const koParts = (f, o) => {
      const parts = [];
      const add = (type, value) => parts.push({ type, value: String(value) });
      const lit = value => parts.push({ type: 'literal', value });
      const weekday = o.weekday ? (o.weekday === 'long' ? koDays[f.w] + '요일' : koDays[f.w]) : null;
      const textMonth = o.month === 'long' || o.month === 'short' || o.month === 'narrow';
      const yv = o.year === '2-digit' ? pad2(f.y % 100) : f.y, mv = o.month === '2-digit' ? pad2(f.m + 1) : f.m + 1, dv = o.day === '2-digit' ? pad2(f.d) : f.d;
      const dated = o.year || o.month || o.day;
      if (textMonth || (dated && !(o.month && (o.year || o.day)))) {
        // 2026년 11월 28일 토요일: each with its word.
        const bits = [];
        if (o.year) bits.push(['year', yv, '년']);
        if (o.month) bits.push(['month', textMonth ? f.m + 1 : mv, '월']);
        if (o.day) bits.push(['day', dv, '일']);
        bits.forEach(([t, v, word], i) => { if (i) lit(' '); add(t, v); lit(word); });
        if (weekday) { if (parts.length) lit(' '); if (o.weekday === 'long' || !parts.length) add('weekday', weekday); else { lit('('); add('weekday', weekday); lit(')'); } }
      } else if (dated) {
        // 2026. 11. 28. (토)
        const bits = [];
        if (o.year) bits.push(['year', yv]);
        if (o.month) bits.push(['month', mv]);
        if (o.day) bits.push(['day', dv]);
        bits.forEach(([t, v], i) => { if (i) lit(' '); add(t, v); lit('.'); });
        if (weekday) { lit(' '); if (o.weekday === 'long') add('weekday', weekday); else { lit('('); add('weekday', weekday); lit(')'); } }
      } else if (weekday) {
        add('weekday', weekday);
      }
      if (o.hour || o.minute || o.second) {
        const h12 = o.hour12 !== undefined ? o.hour12 !== false : o.hourCycle ? o.hourCycle === 'h12' || o.hourCycle === 'h11' : true;
        if (parts.length) lit(' ');
        if (h12 && o.hour) { add('dayPeriod', f.h < 12 ? '오전' : '오후'); lit(' '); }
        const hv = h12 ? (f.h % 12 || 12) : f.h;
        if (o.hour && !o.minute && !o.second) { add('hour', o.hour === '2-digit' ? pad2(hv) : hv); lit('시'); }
        else {
          const tbits = [];
          if (o.hour) tbits.push(['hour', o.hour === '2-digit' || !h12 ? pad2(hv) : hv]);
          if (o.minute) tbits.push(['minute', pad2(f.mi)]);
          if (o.second) tbits.push(['second', pad2(f.s)]);
          tbits.forEach(([t, v], i) => { if (i) lit(':'); add(t, v); });
        }
      }
      if (o.timeZoneName) { lit(' '); add('timeZoneName', zoneName(f.zone) || 'GMT+9'); }
      return parts;
    };
    class DateTimeFormat {
      constructor(locales, o = {}) {
        this._ko = korean(locales);
        // How days in numbers and times are written elsewhere: [order, mark, two digits by default, 24 hours].
        const tag = String([].concat(locales || [])[0] || '');
        this._way = /^(sv|lt|(en|fr)-CA)\b/i.test(tag) ? ['ymd', '-', true, !/^en/i.test(tag)] : /^(en-(GB|IE)|fr|it|pt)\b/i.test(tag) ? ['dmy', '/', true, true] : /^(es|vi|el)\b/i.test(tag) ? ['dmy', '/', false, true] :
          /^(de|fi|cs|nb|no|da)\b/i.test(tag) ? ['dmy', '.', false, true] : /^(ru|pl|uk|tr)\b/i.test(tag) ? ['dmy', '.', true, true] : /^(ja|zh)\b/i.test(tag) ? ['ymd', '/', false, true] : /^nl\b/i.test(tag) ? ['dmy', '-', false, true] : null;
        if (this._ko) this._locale = String([].concat(locales)[0]).replace('_', '-');
        if (this._ko && o.dateStyle) {
          // Korean's medium and short are numbers: 2026. 11. 28. and 26. 11. 28.
          const st = { full: { weekday: 'long', year: 'numeric', month: 'long', day: 'numeric' }, long: { year: 'numeric', month: 'long', day: 'numeric' },
                       medium: { year: 'numeric', month: 'numeric', day: 'numeric' }, short: { year: '2-digit', month: 'numeric', day: 'numeric' } }[o.dateStyle];
          if (st) { o = { ...o, ...st }; delete o.dateStyle; }
        }
        this._o = { ...o };
        this._utc = o.timeZone && /^(utc|gmt|etc\/utc)$/i.test(o.timeZone);
        const any = ['weekday', 'era', 'year', 'month', 'day', 'hour', 'minute', 'second', 'dateStyle', 'timeStyle'].some(k => o[k] !== undefined);
        if (!any) Object.assign(this._o, { year: 'numeric', month: 'numeric', day: 'numeric' });
        if (o.dateStyle) Object.assign(this._o, { full: { weekday: 'long', year: 'numeric', month: 'long', day: 'numeric' }, long: { year: 'numeric', month: 'long', day: 'numeric' },
          medium: { year: 'numeric', month: 'short', day: 'numeric' }, short: { year: '2-digit', month: 'numeric', day: 'numeric' } }[o.dateStyle] || {});
        if (o.timeStyle) Object.assign(this._o, { hour: 'numeric', minute: '2-digit', ...(o.timeStyle === 'short' ? {} : { second: '2-digit' }) });
      }
      _fields(d) {
        d = d === undefined ? new Date() : new Date(typeof d === 'object' ? d.getTime() : d);
        if (Number.isNaN(d.getTime())) throw new RangeError('Invalid time value');
        // In the zone asked for: its wall clock is UTC's, shifted by the zone's offset then.
        const zone = zoneInfo(this._o.timeZone, d.getTime());
        const u = !!zone || this._utc;
        const w = zone ? new Date(d.getTime() + zone.offset * 60000) : d;
        return { y: u ? w.getUTCFullYear() : d.getFullYear(), m: u ? w.getUTCMonth() : d.getMonth(), d: u ? w.getUTCDate() : d.getDate(),
                 w: u ? w.getUTCDay() : d.getDay(), h: u ? w.getUTCHours() : d.getHours(), mi: u ? w.getUTCMinutes() : d.getMinutes(),
                 s: u ? w.getUTCSeconds() : d.getSeconds(), date: d, zone };
      }
      formatToParts(date) {
        if (this._ko) return koParts(this._fields(date), this._o);
        const f = this._fields(date), o = this._o, parts = [];
        const add = (type, value) => { if (parts.length) parts.push({ type: 'literal', value: type === 'dayPeriod' ? ' ' : parts[parts.length - 1].sep || ', ' }); parts.push({ type, value: String(value) }); };
        const textMonth = o.month === 'long' || o.month === 'short' || o.month === 'narrow';
        if (o.weekday) add('weekday', o.weekday === 'long' ? daysLong[f.w] : daysLong[f.w].slice(0, o.weekday === 'narrow' ? 1 : 3));
        if (textMonth) {
          const m = o.month === 'long' ? monthsLong[f.m] : monthsLong[f.m].slice(0, o.month === 'narrow' ? 1 : 3);
          if (parts.length) parts.push({ type: 'literal', value: ', ' });
          parts.push({ type: 'month', value: m });
          if (o.day) parts.push({ type: 'literal', value: ' ' }, { type: 'day', value: String(o.day === '2-digit' ? pad2(f.d) : f.d) });
          if (o.year) parts.push({ type: 'literal', value: o.day ? ', ' : ' ' }, { type: 'year', value: String(o.year === '2-digit' ? pad2(f.y % 100) : f.y) });
        } else if (o.month || o.day || o.year) {
          const bits = [];
          if (o.month) bits.push(['month', o.month === '2-digit' ? pad2(f.m + 1) : f.m + 1]);
          if (o.day) bits.push(['day', o.day === '2-digit' ? pad2(f.d) : f.d]);
          if (o.year) bits.push(['year', o.year === '2-digit' ? pad2(f.y % 100) : f.y]);
          const way = this._way;
          if (way) {
            bits.sort((a, b) => way[0].indexOf(a[0][0]) - way[0].indexOf(b[0][0]));
            if (way[2]) for (const b of bits) if (b[0] !== 'year') b[1] = pad2(+b[1]);
          }
          if (parts.length) parts.push({ type: 'literal', value: ', ' });
          bits.forEach(([t, v], i) => { if (i) parts.push({ type: 'literal', value: way ? way[1] : '/' }); parts.push({ type: t, value: String(v) }); });
        }
        if (o.hour || o.minute || o.second) {
          const h12 = o.hour12 !== undefined ? !!o.hour12 : o.hourCycle ? /^h1[12]$/.test(o.hourCycle) : !this._way?.[3];
          if (parts.length) parts.push({ type: 'literal', value: this._way?.[0] === 'ymd' ? ' ' : ', ' });
          const hv = h12 ? (f.h % 12 || 12) : f.h;
          const tbits = [];
          if (o.hour) tbits.push(['hour', o.hour === '2-digit' || !h12 ? pad2(hv) : hv]);
          if (o.minute) tbits.push(['minute', pad2(f.mi)]);
          if (o.second) tbits.push(['second', pad2(f.s)]);
          tbits.forEach(([t, v], i) => { if (i) parts.push({ type: 'literal', value: ':' }); parts.push({ type: t, value: String(v) }); });
          if (h12 && o.hour) parts.push({ type: 'literal', value: ' ' }, { type: 'dayPeriod', value: f.h < 12 ? 'AM' : 'PM' });
        }
        if (o.timeZoneName) parts.push({ type: 'literal', value: ' ' }, { type: 'timeZoneName', value: zoneName(f.zone) || (this._utc ? 'UTC' : (String(f.date).match(/\(([^)]+)\)/) || [, 'GMT'])[1]) });
        return parts;
      }
      format(date) { return this.formatToParts(date).map(p => p.value).join(''); }
      // What the two have in common is said once: "Jan 3 – 7, 2026", "1:00 – 3:00 PM".
      formatRangeToParts(a, b) {
        const x = this.formatToParts(a), y = this.formatToParts(b), text = (l) => l.map((p) => p.value).join('');
        const from = (l, source) => l.map((p) => ({ ...p, source }));
        if (text(x) === text(y)) return from(x, 'shared');
        const get = (l, t) => l.find((p) => p.type === t)?.value, same = (...ts) => ts.every((t) => get(x, t) === get(y, t));
        const times = ['hour', 'minute', 'second', 'dayPeriod'], timed = x.some((p) => times.includes(p.type));
        const month = x.findIndex((p) => p.type === 'month'), words = month >= 0 && (/\D/.test(x[month].value) || /^월/.test(x[month + 1]?.value ?? ''));
        let head = 0, tail = 0;
        if (x.length === y.length) {
          const alike = (i, j) => x[i].type === y[j].type && x[i].value === y[j].value, n = x.length;
          if (timed && same('weekday', 'year', 'month', 'day')) {
            head = x.findIndex((p) => times.includes(p.type));
            if (same('dayPeriod') && get(x, 'dayPeriod') !== undefined) {
              if (x[head].type === 'dayPeriod') head += 2;
              else while (tail < n - head && alike(n - 1 - tail, n - 1 - tail) && !['hour', 'minute', 'second'].includes(x[n - 1 - tail].type)) tail++;
            } else while (tail < n - head && ['timeZoneName', 'literal'].includes(x[n - 1 - tail].type) && x.slice(n - 1 - tail).some((p) => p.type === 'timeZoneName') && alike(n - 1 - tail, n - 1 - tail)) tail++;
          } else if (!timed && words && same('year')) {
            if (same('month')) while (head < n && alike(head, head)) head++;
            else if (x[0].type === 'year') while (head < n && alike(head, head)) head++;
            while (tail < n - head && alike(n - 1 - tail, n - 1 - tail)) tail++;
            if (this._ko && tail) tail = 0;   // (3일~7일)
          }
        }
        const between = this._ko && (words || timed) ? '~' : this._ko ? ' ~ ' : ' – ';
        return [...from(x.slice(0, head), 'shared'), ...from(x.slice(head, x.length - tail), 'startRange'), { type: 'literal', value: between, source: 'shared' },
                ...from(y.slice(head, y.length - tail), 'endRange'), ...from(x.slice(x.length - tail), 'shared')];
      }
      formatRange(a, b) {
        if (a === undefined || b === undefined) throw new TypeError('startDate or endDate cannot be undefined');
        return this.formatRangeToParts(a, b).map((p) => p.value).join('');
      }
      // (With none asked for, the machine's own zone, as dates are shown in: a page converting
      // with what this says showed Seoul's 1:31 AM as the day before.)
      resolvedOptions() { return { locale: this._ko ? this._locale : locale, calendar: 'gregory', numberingSystem: 'latn', timeZone: this._o.timeZone || (this._utc ? 'UTC' : localZoneName()), ...this._o }; }
      static supportedLocalesOf(l) { return [].concat(l || []).length ? [locale] : []; }
    }
    class RelativeTimeFormat {
      constructor(locales, o = {}) { this._numeric = o.numeric || 'always'; this._style = o.style || 'long'; this._ko = korean(locales); }
      format(v, unit) {
        v = Number(v); unit = String(unit).replace(/s$/, '');
        if (this._ko) {
          if (this._numeric === 'auto') {
            const words = { day: { '-2': '그저께', '-1': '어제', '0': '오늘', '1': '내일', '2': '모레' }, year: { '-1': '작년', '0': '올해', '1': '내년' },
                            month: { '-1': '지난달', '0': '이번 달', '1': '다음 달' }, week: { '-1': '지난주', '0': '이번 주', '1': '다음 주' }, second: { '0': '지금' } };
            if (words[unit] && words[unit][String(v)] !== undefined) return words[unit][String(v)];
          }
          const word = { second: '초', minute: '분', hour: '시간', day: '일', week: '주', month: '개월', quarter: '분기', year: '년' }[unit] || unit;
          return new NumberFormat().format(Math.abs(v)) + word + (v < 0 || Object.is(v, -0) ? ' 전' : ' 후');
        }
        // CLDR's English, as Chromium has it: short "3 wk. ago", narrow "3w ago" (eleventy's
        // news badge "1w"); last, this and next by the short names in both.
        const long = this._style === 'long', narrow = this._style === 'narrow';
        if (this._numeric === 'auto') {
          const near = long ? { year: 'year', quarter: 'quarter', month: 'month', week: 'week' } : { year: 'yr.', quarter: 'qtr.', month: 'mo.', week: 'wk.' };
          if (near[unit] && (v === -1 || v === 0 || v === 1)) return ['last ', 'this ', 'next '][v + 1] + near[unit];
          const words = { day: { '-1': 'yesterday', '0': 'today', '1': 'tomorrow' }, second: { '0': 'now' }, minute: { '0': 'this minute' }, hour: { '0': 'this hour' } };
          if (words[unit] && words[unit][String(v)] !== undefined) return words[unit][String(v)];
        }
        const n = Math.abs(v), label = n === 1 ? unit : unit + 's', number = new NumberFormat().format(n);
        const shown = narrow ? number + ({ second: 's', minute: 'm', hour: 'h', day: 'd', week: 'w', month: 'mo', year: 'y', quarter: 'q' }[unit] || ' ' + label) :
          number + ' ' + (long ? label : { second: 'sec.', minute: 'min.', hour: 'hr.', day: n === 1 ? 'day' : 'days', week: 'wk.', month: 'mo.', year: 'yr.', quarter: n === 1 ? 'qtr.' : 'qtrs.' }[unit] || label);
        return v < 0 || Object.is(v, -0) ? shown + ' ago' : 'in ' + shown;
      }
      formatToParts(v, unit) { return [{ type: 'literal', value: this.format(v, unit) }]; }
      resolvedOptions() { return { locale, style: this._style, numeric: this._numeric, numberingSystem: 'latn' }; }
    }
    class PluralRules {
      constructor(locales, o = {}) { this._type = o.type || 'cardinal'; }
      select(n) {
        n = Number(n);
        if (this._type === 'ordinal') { const t = n % 10, h = n % 100; return t === 1 && h !== 11 ? 'one' : t === 2 && h !== 12 ? 'two' : t === 3 && h !== 13 ? 'few' : 'other'; }
        return n === 1 ? 'one' : 'other';
      }
      resolvedOptions() { return { locale, type: this._type, pluralCategories: this._type === 'ordinal' ? ['few', 'one', 'two', 'other'] : ['one', 'other'] }; }
    }
    class ListFormat {
      constructor(locales, o = {}) { this._type = o.type || 'conjunction'; this._style = o.style || 'long'; this._ko = /^ko\b/i.test(String([].concat(locales || [])[0] || '')); }
      // English (CLDR): "A, B, and C", "A and B"; short conjunctions with "&", narrow ones
      // with commas only; units "A, B, C" or (narrow) "A B C".
      formatToParts(list) {
        const a = Array.from(list, String), parts = [];
        const unit = this._type === 'unit', narrow = this._style === 'narrow';
        let word = this._type === 'disjunction' ? 'or' : this._style === 'short' ? '&' : 'and';
        const kor = this._type === 'disjunction' ? ' 또는 ' : ' 및 ';
        const pair = this._ko && !unit ? kor : unit ? (narrow ? ' ' : ', ') : (!narrow || this._type === 'disjunction') ? ' ' + word + ' ' : ', ';
        const end = this._ko && !unit ? kor : unit ? (narrow ? ' ' : ', ') : (!narrow || this._type === 'disjunction') ? ', ' + word + ' ' : ', ';
        const mid = unit && narrow ? ' ' : ', ';
        a.forEach((v, i) => {
          if (i > 0) parts.push({ type: 'literal', value: a.length === 2 ? pair : i === a.length - 1 ? end : mid });
          parts.push({ type: 'element', value: v });
        });
        return parts;
      }
      format(list) { return this.formatToParts(list).map(p => p.value).join(''); }
      resolvedOptions() { return { locale, type: this._type, style: this._style }; }
    }
    const collate = String.prototype.localeCompare, call = Function.prototype.call.bind(Function.prototype.call);
    class Collator {
      constructor(locales, o) {
        o = o ?? {};
        const l = String([].concat(locales ?? [])[0] ?? '');
        this._sens = o.sensitivity || 'variant';
        this._numeric = o.numeric === undefined ? /-u-(?:.*-)?kn(?:-true)?(?:-|$)/.test(l) : !!o.numeric;
        this._locale = l;
        this._how = '\x01' + (this._numeric ? 'n' : '') + (this._sens === 'accent' || this._sens === 'variant' ? 'a' : '') + (this._sens === 'case' || this._sens === 'variant' ? 'c' : '');
      }
      compare(a, b) { return call(collate, String(a), String(b), this._locale, this._how); }
      resolvedOptions() { return { locale, usage: 'sort', sensitivity: this._sens, numeric: this._numeric }; }
    }
    class Segmenter {
      constructor(locales, o = {}) { this._g = o.granularity || 'grapheme'; }
      segment(text) {
        text = String(text);
        const out = [];
        // (Beside words, each sign is one of its own; spaces go together.)
        if (this._g === 'word') { const re = /[\p{L}\p{N}_][\p{L}\p{N}\p{M}_]*(?:['’.][\p{L}\p{N}_][\p{L}\p{N}\p{M}_]*)*|\r\n|[ \t\u00A0]+|[^]\p{M}*/gu; let m; while ((m = re.exec(text))) out.push({ segment: m[0], index: m.index, input: text, isWordLike: /[\p{L}\p{N}]/u.test(m[0]) }); }
        else if (this._g === 'sentence') { const re = /[^.!?]+[.!?]*\s*/g; let m; while ((m = re.exec(text))) out.push({ segment: m[0], index: m.index, input: text }); }
        else for (let i = 0; i < text.length;) { const segment = graphemeAt(text, i); out.push({ segment, index: i, input: text }); i += segment.length; }
        out.containing = idx => out.find(s => idx >= s.index && idx < s.index + s.segment.length);
        return out;
      }
    }
    // The names of languages, countries and currencies, in English or Korean: those pages list most.
    const displayed = {
      language: 'en English 영어|ko Korean 한국어|ja Japanese 일본어|zh Chinese 중국어|zh-Hans Simplified_Chinese 중국어(간체)|zh-Hant Traditional_Chinese 중국어(번체)|de German 독일어|fr French 프랑스어|es Spanish 스페인어|it Italian 이탈리아어|pt Portuguese 포르투갈어|pt-BR Brazilian_Portuguese 포르투갈어(브라질)|ru Russian 러시아어|ar Arabic 아랍어|hi Hindi 힌디어|bn Bangla 벵골어|id Indonesian 인도네시아어|ms Malay 말레이어|vi Vietnamese 베트남어|th Thai 태국어|tr Turkish 튀르키예어|nl Dutch 네덜란드어|pl Polish 폴란드어|sv Swedish 스웨덴어|da Danish 덴마크어|fi Finnish 핀란드어|nb Norwegian_Bokmål 노르웨이어(보크말)|no Norwegian 노르웨이어|cs Czech 체코어|sk Slovak 슬로바키아어|hu Hungarian 헝가리어|ro Romanian 루마니아어|bg Bulgarian 불가리아어|uk Ukrainian 우크라이나어|el Greek 그리스어|he Hebrew 히브리어|fa Persian 페르시아어|ur Urdu 우르두어|mn Mongolian 몽골어|km Khmer 크메르어|my Burmese 버마어|ne Nepali 네팔어|en-US American_English 영어(미국)|en-GB British_English 영어(영국)',
      region: 'US United_States 미국|KR South_Korea 대한민국|KP North_Korea 북한|JP Japan 일본|CN China 중국|TW Taiwan 대만|HK Hong_Kong_SAR_China 홍콩(중국_특별행정구)|GB United_Kingdom 영국|DE Germany 독일|FR France 프랑스|ES Spain 스페인|IT Italy 이탈리아|PT Portugal 포르투갈|NL Netherlands 네덜란드|BE Belgium 벨기에|CH Switzerland 스위스|AT Austria 오스트리아|SE Sweden 스웨덴|NO Norway 노르웨이|DK Denmark 덴마크|FI Finland 핀란드|IE Ireland 아일랜드|PL Poland 폴란드|CZ Czechia 체코|HU Hungary 헝가리|GR Greece 그리스|RU Russia 러시아|UA Ukraine 우크라이나|TR Türkiye 튀르키예|CA Canada 캐나다|MX Mexico 멕시코|BR Brazil 브라질|AR Argentina 아르헨티나|CL Chile 칠레|CO Colombia 콜롬비아|PE Peru 페루|AU Australia 오스트레일리아|NZ New_Zealand 뉴질랜드|IN India 인도|ID Indonesia 인도네시아|MY Malaysia 말레이시아|SG Singapore 싱가포르|TH Thailand 태국|VN Vietnam 베트남|PH Philippines 필리핀|MN Mongolia 몽골|KH Cambodia 캄보디아|NP Nepal 네팔|PK Pakistan 파키스탄|BD Bangladesh 방글라데시|SA Saudi_Arabia 사우디아라비아|AE United_Arab_Emirates 아랍에미리트|IL Israel 이스라엘|EG Egypt 이집트|ZA South_Africa 남아프리카|NG Nigeria 나이지리아|KE Kenya 케냐|MA Morocco 모로코',
      currency: 'USD US_Dollar 미국_달러|KRW South_Korean_Won 대한민국_원|JPY Japanese_Yen 일본_엔|EUR Euro 유로|GBP British_Pound 영국_파운드|CNY Chinese_Yuan 중국_위안화|HKD Hong_Kong_Dollar 홍콩_달러|TWD New_Taiwan_Dollar 신_타이완_달러|AUD Australian_Dollar 호주_달러|CAD Canadian_Dollar 캐나다_달러|CHF Swiss_Franc 스위스_프랑|SGD Singapore_Dollar 싱가포르_달러|NZD New_Zealand_Dollar 뉴질랜드_달러|THB Thai_Baht 태국_밧|VND Vietnamese_Dong 베트남_동|INR Indian_Rupee 인도_루피|IDR Indonesian_Rupiah 인도네시아_루피아|MYR Malaysian_Ringgit 말레이시아_링깃|PHP Philippine_Peso 필리핀_페소',
      script: 'Latn Latin 로마자|Kore Korean 한국어|Hang Hangul 한글|Hans Simplified_Han 한자_간체|Hant Traditional_Han 한자_번체|Jpan Japanese 일본_문자|Cyrl Cyrillic 키릴_문자|Arab Arabic 아랍_문자',
    };
    const displayMaps = {};
    class DisplayNames {
      constructor(locales, o) {
        if (o === null || typeof o !== 'object') throw new TypeError('DisplayNames needs options');
        if (!['language', 'region', 'script', 'currency', 'calendar', 'dateTimeField'].includes(o.type)) throw new (o.type === undefined ? TypeError : RangeError)('DisplayNames: no such type');
        this._type = o.type;
        this._fallback = o.fallback || 'code';
        this._ko = /^ko\b/i.test(String([].concat(locales ?? [])[0] ?? ''));
      }
      of(code) {
        const type = this._type;
        code = String(code);
        if (type === 'region' || type === 'currency') code = code.toUpperCase();
        const names = displayMaps[type] ??= new Map((displayed[type] || '').split('|').filter(Boolean).map((l) => { const [k, en, ko] = l.split(' '); return [k, [en.replaceAll('_', ' '), ko.replaceAll('_', ' ')]]; }));
        const name = (k) => names.get(k)?.[this._ko ? 1 : 0];
        let got = name(code);
        if (!got && type === 'language') {   // (a language as one country has it: "French (Canada)")
          const [l, r] = code.split('-'), base = name(l);
          if (base && r && /^[A-Za-z]{2}$/.test(r)) got = this._ko ? base + '(' + new DisplayNames('ko', { type: 'region' }).of(r) + ')' : base + ' (' + new DisplayNames('en', { type: 'region' }).of(r) + ')';
        }
        return got ?? (this._fallback === 'none' ? undefined : code);
      }
      resolvedOptions() { return { locale: this._ko ? 'ko' : locale, style: 'long', type: this._type, fallback: this._fallback }; }
    }
    // compare and format are getters giving bound functions: they work as callbacks.
    for (const [C, name] of [[Collator, 'compare'], [NumberFormat, 'format'], [DateTimeFormat, 'format']]) {
      const plain = C.prototype[name];
      const cache = Symbol(name);
      Object.defineProperty(C.prototype, name, { configurable: true, get() { return this[cache] || (this[cache] = plain.bind(this)); } });
    }
    // Intl.Locale: a BCP 47 tag taken apart (language, script, region, -u- keywords), and
    // the options that override them (Spotify's player makes one).
    class Locale {
      constructor(tag, options = {}) {
        if (typeof tag !== 'string' && !(tag instanceof Locale)) throw new TypeError('a locale must be a string or a Locale');
        const parts = String(tag).replace(/_/g, '-').split('-');
        if (!parts[0] || !/^[a-zA-Z]{2,8}$/.test(parts[0])) throw new RangeError('invalid language tag: ' + tag);
        this._language = parts[0].toLowerCase();
        let i = 1;
        if (parts[i] && /^[a-zA-Z]{4}$/.test(parts[i])) { this._script = parts[i][0].toUpperCase() + parts[i].slice(1).toLowerCase(); i++; }
        if (parts[i] && /^([a-zA-Z]{2}|\d{3})$/.test(parts[i])) { this._region = parts[i].toUpperCase(); i++; }
        this._keywords = {};
        const u = parts.findIndex((p, j) => j >= i && p.toLowerCase() === 'u');
        if (u >= 0) {
          for (let j = u + 1; j < parts.length && parts[j].length > 1; ) {
            const key = parts[j++].toLowerCase(), vals = [];
            while (j < parts.length && parts[j].length > 2) vals.push(parts[j++].toLowerCase());
            this._keywords[key] = vals.join('-') || 'true';
          }
        }
        for (const [opt, key] of [['calendar', 'ca'], ['collation', 'co'], ['hourCycle', 'hc'], ['caseFirst', 'kf'], ['numberingSystem', 'nu']])
          if (options[opt] !== undefined) this._keywords[key] = String(options[opt]);
        if (options.numeric !== undefined) this._keywords.kn = options.numeric ? 'true' : 'false';
        if (options.language !== undefined) this._language = String(options.language).toLowerCase();
        if (options.script !== undefined) this._script = String(options.script);
        if (options.region !== undefined) this._region = String(options.region).toUpperCase();
      }
      get language() { return this._language; }
      get script() { return this._script; }
      get region() { return this._region; }
      get baseName() { return [this._language, this._script, this._region].filter(Boolean).join('-'); }
      get calendar() { return this._keywords.ca; }
      get collation() { return this._keywords.co; }
      get hourCycle() { return this._keywords.hc; }
      get caseFirst() { return this._keywords.kf; }
      get numberingSystem() { return this._keywords.nu; }
      get numeric() { return this._keywords.kn === 'true'; }
      toString() {
        const keys = Object.keys(this._keywords).sort();
        return this.baseName + (keys.length ? '-u-' + keys.map(k => this._keywords[k] === 'true' ? k : k + '-' + this._keywords[k]).join('-') : '');
      }
      // Likely subtags for the languages pages ask about; others as they are.
      maximize() {
        const likely = { en: ['Latn', 'US'], ko: ['Kore', 'KR'], ja: ['Jpan', 'JP'], zh: ['Hans', 'CN'], de: ['Latn', 'DE'], fr: ['Latn', 'FR'],
                         es: ['Latn', 'ES'], pt: ['Latn', 'BR'], ru: ['Cyrl', 'RU'], it: ['Latn', 'IT'], ar: ['Arab', 'EG'], hi: ['Deva', 'IN'] }[this._language];
        const m = new Locale(this.toString());
        if (likely) { m._script = m._script || likely[0]; m._region = m._region || likely[1]; }
        return m;
      }
      minimize() { const m = new Locale(this.toString()); m._script = undefined; return m; }
      getWeekInfo() { return { firstDay: this._region === 'US' || this._region === 'KR' || this._region === 'JP' ? 7 : 1, weekend: [6, 7], minimalDays: 1 }; }
      getTextInfo() { return { direction: ['ar', 'he', 'fa', 'ur'].includes(this._language) ? 'rtl' : 'ltr' }; }
      get [Symbol.toStringTag]() { return 'Intl.Locale'; }
    }
    // These three may be called without new (Intl.DateTimeFormat().resolvedOptions()).
    const callable = (C) => new Proxy(C, { apply(target, self, args) { return new target(...args); } });
    // A tag's case as BCP 47 has it: en-US, zh-Hant-TW, de-u-co-phonebk; each once.
    const canonicalTag = (t) => {
      let ext = false;
      return String(t).split(/[-_]/).map((p, i) => {
        if (i === 0) return p.toLowerCase();
        if (p.length === 1) ext = true;
        if (ext) return p.toLowerCase();
        if (p.length === 4 && /^[a-z]+$/i.test(p)) return p[0].toUpperCase() + p.slice(1).toLowerCase();
        if ((p.length === 2 && /^[a-z]+$/i.test(p)) || /^\d{3}$/.test(p)) return p.toUpperCase();
        return p.toLowerCase();
      }).join('-');
    };
    const canonicalList = (l) => [...new Set([].concat(l === undefined || l === null ? [] : l).map(canonicalTag))];
    Object.assign(Intl, { NumberFormat: callable(NumberFormat), DateTimeFormat: callable(DateTimeFormat), RelativeTimeFormat, PluralRules, ListFormat,
                          Collator: callable(Collator), Segmenter, DisplayNames, Locale,
      getCanonicalLocales: canonicalList, supportedValuesOf: () => [] });
    Object.defineProperty(Intl, Symbol.toStringTag, { value: 'Intl', configurable: true });
    // Each takes whatever locale it's asked for (tving.com's Next.js app asked
    // PluralRules.supportedLocalesOf, which wasn't there, and stopped).
    for (const name of ['NumberFormat', 'DateTimeFormat', 'RelativeTimeFormat', 'PluralRules', 'ListFormat', 'Collator', 'Segmenter', 'DisplayNames'])
      if (Intl[name]) Object.defineProperty(Intl[name], 'supportedLocalesOf', {
        value: function supportedLocalesOf(l) { return canonicalList(l); }, writable: true, configurable: true });
    // The library's locale-sensitive methods, through the same formats.
    Number.prototype.toLocaleString = function (l, o) { return new NumberFormat(l, o).format(this.valueOf()); };
    // Options that name no fields (a timeZone only, hour12...) get the method's defaults.
    const dateKeys = ['weekday', 'era', 'year', 'month', 'day', 'dateStyle'], timeKeys = ['hour', 'minute', 'second', 'dayPeriod', 'timeStyle', 'fractionalSecondDigits'];
    const has = (o, keys) => keys.some(k => o[k] !== undefined);
    const dateDefaults = { year: 'numeric', month: 'numeric', day: 'numeric' }, timeDefaults = { hour: 'numeric', minute: '2-digit', second: '2-digit' };
    Date.prototype.toLocaleDateString = function (l, o = {}) { return new DateTimeFormat(l, has(o, dateKeys) ? o : { ...o, ...dateDefaults }).format(this); };
    Date.prototype.toLocaleTimeString = function (l, o = {}) { return new DateTimeFormat(l, has(o, timeKeys) ? o : { ...o, ...timeDefaults }).format(this); };
    Date.prototype.toLocaleString = function (l, o = {}) {
      return new DateTimeFormat(l, has(o, dateKeys) || has(o, timeKeys) ? o : { ...o, ...dateDefaults, ...timeDefaults }).format(this);
    };
  }

  // Popovers' own behaviour: a button with popovertarget shows, hides or toggles its
  // popover when clicked (unless the click was called off); an auto popover goes away at a
  // click outside it (and its button) or Escape (notion.com's language menu).
  if (typeof document !== 'undefined' && document.addEventListener) {
    const invoker = t => { for (let e = t; e && e.nodeType === 1; e = e.parentNode) if (e.hasAttribute && e.hasAttribute('popovertarget')) return e; return null; };
    const openAuto = () => Array.from(document.querySelectorAll('[popover]:popover-open')).filter(p => (p.getAttribute('popover') || 'auto') !== 'manual');
    document.addEventListener('click', e => {
      const b = invoker(e.target);
      const target = b && document.getElementById(b.getAttribute('popovertarget'));
      if (!e.defaultPrevented && target && target.hasAttribute('popover') && !(b.disabled)) {
        const action = (b.getAttribute('popovertargetaction') || 'toggle').toLowerCase();
        try {
          if (action === 'show') target.showPopover();
          else if (action === 'hide') target.hidePopover();
          else target.togglePopover();
        } catch (x) {}
      }
      for (const p of openAuto())   // (one the page opened at this very click stays)
        if (menusWere.has(p) && !p.contains(e.target) && p !== target && p !== commanded(e) && !(b && document.getElementById(b.getAttribute('popovertarget')) === p)) p.hidePopover();
      // closedby=any: a press outside the topmost dialog asks it to go. (On what's behind a
      // modal one, the press is the dialog's own, beside its box.)
      const top = was && Array.from(document.querySelectorAll('dialog[open]')).pop();
      if (top && top === was && !e.defaultPrevented && top.closedBy === 'any' && e.detail > 0) {
        const at = top.getBoundingClientRect();
        const beside = e.clientX < at.left || e.clientX >= at.right || e.clientY < at.top || e.clientY >= at.bottom;
        if (e.target === top ? beside : !top.contains(e.target)) top.requestClose();
      }
    });
    // A button with commandfor: what it's for hears `command`, and unless that's called off
    // does it (a dialog's or popover's own; one of the page's, --its-name, is only told).
    const commanded = e => {
      let b = e.target;
      while (b && b.nodeType === 1 && b.localName !== 'button') b = b.parentNode;
      const id = b && b.nodeType === 1 && !b.disabled && b.getAttribute('commandfor');
      return (id && b.getRootNode().getElementById?.(id)) || null;
    };
    global.CommandEvent = class CommandEvent extends Event {
      #source; #command;
      constructor(type, init = {}) { super(type, init); this.#source = init.source ?? null; this.#command = String(init.command ?? ''); }
      get source() { return this.#source; }
      get command() { return this.#command; }
      get [Symbol.toStringTag]() { return 'CommandEvent'; }
    };
    // (Pages bring their own stand-in where a button hasn't these, and it'd be done twice.)
    if (typeof HTMLButtonElement === 'function') Object.defineProperties(HTMLButtonElement.prototype, {
      commandForElement: {
        get() { const id = this.getAttribute('commandfor'); return id ? this.getRootNode().getElementById?.(id) ?? null : null; },
        set(v) { if (!v) { this.removeAttribute('commandfor'); return; } if (!v.id) v.id = 'command-' + Math.random().toString(36).slice(2); this.setAttribute('commandfor', v.id); },
        enumerable: true, configurable: true },
      command: {
        get() { const v = this.getAttribute('command') || '', k = v.toLowerCase(); return v.startsWith('--') || ['show-modal', 'close', 'request-close', 'show-popover', 'hide-popover', 'toggle-popover'].includes(k) ? (v.startsWith('--') ? v : k) : ''; },
        set(v) { this.setAttribute('command', String(v)); },
        enumerable: true, configurable: true },
    });
    let was = null, menusWere = new Set();   // the topmost dialog, and the menus, as the press began: what it opened stays
    document.addEventListener('click', () => { menusWere = new Set(openAuto()); was = Array.from(document.querySelectorAll('dialog[open]')).pop() || null; }, true);
    document.addEventListener('click', e => {
      const target = !e.defaultPrevented && commanded(e);
      if (!target) return;
      let b = e.target;
      while (b.localName !== 'button') b = b.parentNode;
      const said = b.getAttribute('command') || '', known = said.toLowerCase();
      const does = {
        'show-modal': () => target.localName === 'dialog' && !target.open && target.showModal(),
        'close': () => target.localName === 'dialog' && target.open && target.close(b.getAttribute('value') ?? undefined),
        'request-close': () => target.localName === 'dialog' && target.open && target.requestClose(b.getAttribute('value') ?? undefined),
        'show-popover': () => target.hasAttribute('popover') && !target.matches(':popover-open') && target.showPopover(),
        'hide-popover': () => target.hasAttribute('popover') && target.matches(':popover-open') && target.hidePopover(),
        'toggle-popover': () => target.hasAttribute('popover') && target.togglePopover(),
      };
      const own = Object.hasOwn(does, known);
      if (!own && !said.startsWith('--')) return;
      const told = new CommandEvent('command', { cancelable: true, source: b, command: own ? known : said });
      if (target.dispatchEvent(told) && own) try { does[known](); } catch (x) {}
    });
    document.addEventListener('keydown', e => {
      const menus = e.key === 'Escape' && !e.defaultPrevented ? openAuto() : [];
      for (const p of menus) p.hidePopover();
      // Escape asks the topmost modal dialog to go: a cancel it may call off, then close.
      // (A menu over it goes first, by a press of its own.)
      if (e.key === 'Escape' && !e.defaultPrevented && !menus.length) {
        const modal = Array.from(document.querySelectorAll('dialog:modal')).pop();
        if (modal && modal.closedBy !== 'none') modal.requestClose();
      }
    });
  }

  // A link's address in parts, as HTMLAnchorElement and HTMLAreaElement have them.
  // (And its address, said as text: '' + link.)
  for (const name of ['HTMLAnchorElement', 'HTMLAreaElement'])
    if (typeof global[name] === 'function')
      Object.defineProperty(global[name].prototype, 'toString', { value: { toString() { return this.href; } }.toString, writable: true, enumerable: true, configurable: true });
  for (const name of ['HTMLAnchorElement', 'HTMLAreaElement']) {
    const proto = global[name] && global[name].prototype;
    if (!proto) continue;
    const url = el => { try { return new URL(el.getAttribute('href') || '', document.baseURI); } catch (e) { return null; } };
    for (const part of ['protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash', 'origin', 'username', 'password']) {
      Object.defineProperty(proto, part, {
        get() { const u = url(this); return u ? u[part] : ''; },
        set(v) { const u = url(this); if (u && part !== 'origin') { u[part] = v; this.setAttribute('href', u.href); } },
        configurable: true, enumerable: true });
    }
  }

  // insertAdjacentElement and insertAdjacentText, beside insertAdjacentHTML.
  {
    const place = (el, where, node) => {
      switch (String(where).toLowerCase()) {
        case 'beforebegin': if (!el.parentNode) return null; el.parentNode.insertBefore(node, el); return node;
        case 'afterbegin': el.insertBefore(node, el.firstChild); return node;
        case 'beforeend': el.appendChild(node); return node;
        case 'afterend': if (!el.parentNode) return null; el.parentNode.insertBefore(node, el.nextSibling); return node;
        default: throw new SyntaxError("insertAdjacent: '" + where + "' isn't a position");
      }
    };
    Element.prototype.insertAdjacentElement = function (where, el) { return place(this, where, el); };
    Element.prototype.insertAdjacentText = function (where, text) { place(this, where, document.createTextNode(String(text))); };
  }

  // DOMParser and XMLSerializer.
  {
    const impl = document.implementation;
    const parse = impl.__parseDocument;
    delete impl.__parseDocument;
    class DOMParser {
      parseFromString(text, type) {
        const t = String(type);
        if (!['text/html', 'text/xml', 'application/xml', 'application/xhtml+xml', 'image/svg+xml'].includes(t))
          throw new TypeError("DOMParser can't parse " + t);
        const d = parse.call(impl, String(text), t);
        if (t !== 'text/html') Object.defineProperty(d, 'contentType', { value: t, configurable: true });
        return d;
      }
    }
    Object.defineProperty(Document.prototype, Symbol.toStringTag, { get() { return this.contentType === 'text/html' ? 'HTMLDocument' : 'Document'; }, configurable: true });
    class XMLSerializer {
      serializeToString(node) {
        // As XML: each element closed, a namespace said where it changes.
        const HTML = 'http://www.w3.org/1999/xhtml', text = (t) => t.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
        const quoted = (v) => text(v).replace(/"/g, '&quot;').replace(/\t/g, '&#9;').replace(/\n/g, '&#10;').replace(/\r/g, '&#13;');
        const xml = (n, ns) => {
          if (n.nodeType === 3) return text(n.data);
          if (n.nodeType === 4) return '<![CDATA[' + n.data + ']]>';
          if (n.nodeType === 8) return '<!--' + n.data + '-->';
          if (n.nodeType === 7) return '<?' + n.target + ' ' + n.data + '?>';
          if (n.nodeType === 10) return '<!DOCTYPE ' + n.name + (n.publicId ? ' PUBLIC "' + n.publicId + '" "' + n.systemId + '"' : n.systemId ? ' SYSTEM "' + n.systemId + '"' : '') + '>';
          const inside = (now) => Array.from(n.localName === 'template' && n.content ? n.content.childNodes : n.childNodes, (c) => xml(c, now)).join('');
          if (n.nodeType !== 1) return inside(ns);
          const own = n.namespaceURI, name = own === HTML ? n.localName : n.nodeName, prefixed = name.includes(':');
          let out = '<' + name;
          if (!prefixed && (own || '') !== ns && !n.hasAttribute('xmlns')) out += ' xmlns="' + (own || '') + '"';
          for (const a of n.attributes) {
            if (a.name.startsWith('xlink:') && !n.hasAttribute('xmlns:xlink') && !out.includes('xmlns:xlink')) out += ' xmlns:xlink="http://www.w3.org/1999/xlink"';
            out += ' ' + a.name + '="' + quoted(a.value) + '"';
          }
          const now = prefixed ? ns : own || '', body = inside(now);
          return body || own === HTML && !/^(area|base|br|col|embed|hr|img|input|link|meta|source|track|wbr)$/.test(name) ? out + '>' + body + '</' + name + '>' : out + (own === HTML ? ' />' : '/>');
        };
        if (node && node.nodeType) return xml(node, '');
        return node && node.textContent != null ? String(node.textContent) : '';
      }
    }
    global.DOMParser = DOMParser;
    global.XMLSerializer = XMLSerializer;
  }

  // Range: positions in the tree, and the HTML-to-nodes use pages mostly want of it.
  class Range {
    constructor() {
      this.startContainer = document; this.startOffset = 0;
      this.endContainer = document; this.endOffset = 0;
    }
    get collapsed() { return this.startContainer === this.endContainer && this.startOffset === this.endOffset; }
    get commonAncestorContainer() {
      for (let a = this.startContainer; a; a = a.parentNode) if (a === this.endContainer || a.contains(this.endContainer)) return a;
      return document;
    }
    setStart(node, offset) { this.startContainer = node; this.startOffset = offset >>> 0; }
    setEnd(node, offset) { this.endContainer = node; this.endOffset = offset >>> 0; }
    setStartBefore(node) { this.setStart(node.parentNode, Array.prototype.indexOf.call(node.parentNode.childNodes, node)); }
    setStartAfter(node) { this.setStart(node.parentNode, Array.prototype.indexOf.call(node.parentNode.childNodes, node) + 1); }
    setEndBefore(node) { this.setEnd(node.parentNode, Array.prototype.indexOf.call(node.parentNode.childNodes, node)); }
    setEndAfter(node) { this.setEnd(node.parentNode, Array.prototype.indexOf.call(node.parentNode.childNodes, node) + 1); }
    selectNode(node) { this.setStartBefore(node); this.setEndAfter(node); }
    selectNodeContents(node) { this.setStart(node, 0); this.setEnd(node, node.childNodes ? node.childNodes.length : 0); }
    collapse(toStart) { if (toStart) this.setEnd(this.startContainer, this.startOffset); else this.setStart(this.endContainer, this.endOffset); }
    cloneRange() { const r = new Range(); r.setStart(this.startContainer, this.startOffset); r.setEnd(this.endContainer, this.endOffset); return r; }
    createContextualFragment(html) {
      // Parsed in the start's element, in its namespace (SVG inside an <svg>).
      const n = this.startContainer;
      const ctx = n && n.nodeType === 1 ? n : n && n.parentNode && n.parentNode.nodeType === 1 ? n.parentNode : null;
      const f = document.createDocumentFragment();
      if (ctx && ctx.namespaceURI && ctx.namespaceURI !== 'http://www.w3.org/1999/xhtml') {
        const e = document.createElementNS(ctx.namespaceURI, ctx.localName);
        e.innerHTML = String(html);
        while (e.firstChild) f.appendChild(e.firstChild);
        return f;
      }
      const t = document.createElement('template');
      t.innerHTML = String(html);
      // (Imported: the document's, its custom elements upgraded, as a browser's are.)
      return document.importNode(t.content, true);
    }
    // Its text's boxes, a line's worth each (part of one text node: that part of its
    // boxes, by how far into it the offsets are), and the elements wholly in it; their union.
    getClientRects() {
      const rect = (x, y, w, h) => (typeof DOMRect === 'function' ? new DOMRect(x, y, w, h)
                                    : { x, y, width: w, height: h, left: x, top: y, right: x + w, bottom: y + h });
      const out = [];
      const textBoxes = (t, from, to) => {
        const len = t.data.length;
        const boxes = textRects(t);
        if (!boxes.length || !len) return;
        // The offsets as a share of the text, laid over its boxes one after another.
        const total = boxes.reduce((s, b) => s + b[2], 0);
        let a = total * Math.max(0, Math.min(from, len)) / len, z = total * Math.max(0, Math.min(to, len)) / len, at = 0;
        for (const b of boxes) {
          const s = Math.max(a, at), e = Math.min(z, at + b[2]);
          if (e > s || (s === e && from === to && s >= at && s <= at + b[2])) out.push(rect(b[0] + s - at, b[1], e - s, b[3]));
          at += b[2];
        }
      };
      const sc = this.startContainer, ec = this.endContainer;
      if (!sc) return out;
      if (sc === ec && sc.nodeType === 3) { textBoxes(sc, this.startOffset, this.endOffset); return out; }
      if (sc === ec && sc.nodeType === 1 && this.endOffset - this.startOffset === 1 && sc.childNodes[this.startOffset] && sc.childNodes[this.startOffset].nodeType === 1)
        return Array.from(sc.childNodes[this.startOffset].getClientRects());
      for (const [t, from, to] of rangeTexts(this)) textBoxes(t, from, to);
      return out;
    }
    getBoundingClientRect() {
      const boxes = this.getClientRects().filter(b => b.width > 0 || b.height > 0);
      if (!boxes.length) {
        const n = this.startContainer && this.startContainer.nodeType === 1 ? this.startContainer : this.startContainer && this.startContainer.parentElement;
        if (this.collapsed && n && n.getBoundingClientRect) { const r = n.getBoundingClientRect(); return { x: r.x, y: r.y, width: 0, height: 0, left: r.x, top: r.y, right: r.x, bottom: r.y }; }
        return { x: 0, y: 0, width: 0, height: 0, top: 0, left: 0, right: 0, bottom: 0 };
      }
      const l = Math.min(...boxes.map(b => b.left)), t = Math.min(...boxes.map(b => b.top));
      const r = Math.max(...boxes.map(b => b.right)), b = Math.max(...boxes.map(b => b.bottom));
      return typeof DOMRect === 'function' ? new DOMRect(l, t, r - l, b - t) : { x: l, y: t, width: r - l, height: b - t, left: l, top: t, right: r, bottom: b };
    }
    // Copies of what's in it: a node partly in it with only what's inside.
    cloneContents() {
      const f = document.createDocumentFragment(), sc = this.startContainer, so = this.startOffset, ec = this.endContainer, eo = this.endOffset;
      const copy = (n) => {
        if (n.nodeType !== 1) {
          const c = n.cloneNode(false);
          if (n === sc || n === ec) c.data = n.data.slice(n === sc ? so : 0, n === ec ? eo : undefined);
          return c;
        }
        if (this.intersectsNode(n) && !n.contains(sc) && !n.contains(ec)) return n.cloneNode(true);
        const c = n.cloneNode(false);
        for (const k of n.childNodes) if (this.intersectsNode(k)) c.appendChild(copy(k));
        return c;
      };
      const root = this.commonAncestorContainer;
      if (this.collapsed) return f;
      if (root.nodeType !== 1 && root.nodeType !== 9 && root.nodeType !== 11) f.appendChild(copy(root));
      else for (const k of root.childNodes) if (this.intersectsNode(k)) f.appendChild(copy(k));
      return f;
    }
    intersectsNode(node) {
      const up = node.parentNode;
      if (!up) return true;
      const i = Array.prototype.indexOf.call(up.childNodes, node);
      return comparePlaces(up, i, this.endContainer, this.endOffset) < 0 && comparePlaces(up, i + 1, this.startContainer, this.startOffset) > 0;
    }
    comparePoint(node, offset) {
      return comparePlaces(node, offset, this.startContainer, this.startOffset) < 0 ? -1 : comparePlaces(node, offset, this.endContainer, this.endOffset) > 0 ? 1 : 0;
    }
    isPointInRange(node, offset) { return this.comparePoint(node, offset) === 0; }
    compareBoundaryPoints(how, other) {
      const mine = how === 0 || how === 3 ? [this.startContainer, this.startOffset] : [this.endContainer, this.endOffset];
      const its = how === 0 || how === 1 ? [other.startContainer, other.startOffset] : [other.endContainer, other.endOffset];
      return comparePlaces(...mine, ...its);
    }
    // What's in it, out of the page: what's partly in it keeps the rest. It's then where that was.
    deleteContents() {
      const sc = this.startContainer, so = this.startOffset, ec = this.endContainer, eo = this.endOffset;
      if (this.collapsed) return;
      const chars = (n) => n.nodeType === 3 || n.nodeType === 4 || n.nodeType === 8 || n.nodeType === 7;
      if (sc === ec && chars(sc)) { sc.data = sc.data.slice(0, so) + sc.data.slice(eo); this.collapse(true); return; }
      const root = this.commonAncestorContainer, gone = [];
      const inside = (n) => {
        for (const k of n.childNodes) {
          if (k === sc && chars(k) || k === ec && chars(k)) continue;
          const i = Array.prototype.indexOf.call(n.childNodes, k);
          if (comparePlaces(n, i, sc, so) >= 0 && comparePlaces(n, i + 1, ec, eo) <= 0) gone.push(k);
          else if (this.intersectsNode(k)) inside(k);
        }
      };
      inside(root);
      let at = [sc, so];
      if (!sc.contains(ec)) { let n = sc; while (!n.parentNode.contains(ec)) n = n.parentNode; at = [n.parentNode, Array.prototype.indexOf.call(n.parentNode.childNodes, n) + 1]; }
      if (chars(sc)) { sc.data = sc.data.slice(0, so); at = [sc, so]; }
      for (const n of gone) n.remove();
      if (chars(ec)) ec.data = ec.data.slice(eo);
      this.setStart(...at);
      this.setEnd(...at);
    }
    extractContents() { const f = this.cloneContents(); this.deleteContents(); return f; }
    insertNode(node) {
      let n = this.startContainer, before;
      const whole = this.collapsed;
      if (n.nodeType === 3) {
        const o = this.startOffset;
        before = o >= n.data.length ? n.nextSibling : o === 0 ? n : n.splitText(o);
        n = n.parentNode;
      } else {
        before = n.childNodes[this.startOffset] || null;
      }
      const last = node.nodeType === 11 ? node.lastChild : node;
      if (before === node) before = node.nextSibling;
      n.insertBefore(node, before);
      if (whole && last) this.setEndAfter(last);
    }
    surroundContents(parent) { const f = this.extractContents(); while (parent.firstChild) parent.firstChild.remove(); this.insertNode(parent); parent.appendChild(f); this.selectNode(parent); }
    detach() {}
    toString() { return rangeTexts(this).map(([t, from, to]) => t.data.slice(from, to)).join(''); }
  }
  for (const [name, value] of [['START_TO_START', 0], ['START_TO_END', 1], ['END_TO_END', 2], ['END_TO_START', 3]])
    for (const o of [Range, Range.prototype]) Object.defineProperty(o, name, { value, enumerable: true });
  global.Range = Range;
  if (typeof Document === 'function') Document.prototype.createRange = function createRange() { return new Range(); };
  if (typeof Element === 'function' && !Element.prototype.webkitMatchesSelector)
    Element.prototype.webkitMatchesSelector = Element.prototype.matches;

  // Web Animations. The time is kept here; what's seen is the engine's own animating, told
  // of each change (__xwebMotion) and working out where it is from then on by itself.
  if (typeof Element === 'function' && !Element.prototype.animate) {
    const motion = global.__xwebMotion, moves = global.__xwebMoves;
    delete global.__xwebMotion;
    delete global.__xwebMoves;
    const now = () => performance.now(), all = new Set(), secret = {};
    const kebab = (k) => k.startsWith('--') ? k : k === 'cssFloat' ? 'float' : k === 'cssOffset' ? 'offset' : k.replace(/[A-Z]/g, (c) => '-' + c.toLowerCase());
    const badTime = (what, v) => { throw new TypeError(`${what} must be a number that isn't negative: ${v}`); };
    class DocumentTimeline {
      #from;
      constructor({ originTime = 0 } = {}) { this.#from = Number(originTime) || 0; }
      get currentTime() { return now() - this.#from; }
    }
    // Keyframes, whichever way they're written, in order: [{offset, easing, composite, props: Map}].
    const framesOf = (given) => {
      const out = [], own = (k) => k !== 'offset' && k !== 'easing' && k !== 'composite';
      if (given == null) return out;
      if (typeof given !== 'object') throw new TypeError('Keyframes must be an object or a list of them.');
      if (typeof given[Symbol.iterator] === 'function') {
        for (const f of given) {
          const o = f == null ? {} : f, props = new Map();
          for (const k of Object.keys(o)) if (own(k) && o[k] != null) props.set(k, String(o[k]));
          out.push({ offset: o.offset == null ? null : Number(o.offset), easing: o.easing == null ? 'linear' : String(o.easing), composite: o.composite || 'auto', props });
        }
      } else {
        const listed = (v) => v == null ? [] : Array.isArray(v) ? v : [v], at = new Map(), offsets = listed(given.offset);
        for (const k of Object.keys(given)) {
          if (!own(k)) continue;
          const v = listed(given[k]);
          v.forEach((x, i) => {
            const offset = offsets[i] != null ? Number(offsets[i]) : v.length === 1 ? 1 : i / (v.length - 1);
            if (!at.has(offset)) at.set(offset, new Map());
            at.get(offset).set(k, String(x));
          });
        }
        const easings = listed(given.easing);
        for (const [offset, props] of [...at].sort((a, b) => a[0] - b[0]))
          out.push({ offset, easing: easings.length ? String(easings[out.length % easings.length]) : 'linear', composite: 'auto', props });
      }
      let last = 0;
      for (const f of out) if (f.offset != null) {
        if (!(f.offset >= 0 && f.offset <= 1) || f.offset < last) throw new TypeError('Offsets must be from 0 to 1, and in order.');
        last = f.offset;
      }
      return out;
    };
    // Where those that don't say are: the last at the end, the first at the start, others between.
    const placed = (frames) => {
      const at = frames.map((f) => f.offset), n = at.length;
      if (n && at[n - 1] == null) at[n - 1] = 1;
      if (n > 1 && at[0] == null) at[0] = 0;
      for (let i = 1; i < n; i++) if (at[i] == null) {
        let j = i;
        while (at[j] == null) j++;
        for (let k = i; k < j; k++) at[k] = at[i - 1] + (at[j] - at[i - 1]) * (k - i + 1) / (j - i + 1);
      }
      return at;
    };
    const kTiming = { delay: 0, endDelay: 0, fill: 'auto', iterationStart: 0, iterations: 1, duration: 'auto', direction: 'normal', easing: 'linear' };
    const kDirections = ['normal', 'reverse', 'alternate', 'alternate-reverse'], kFills = ['none', 'forwards', 'backwards', 'both', 'auto'];
    const timed = (into, o) => {
      const t = { ...into };
      for (const k of Object.keys(kTiming)) if (o[k] !== undefined) t[k] = o[k];
      for (const k of ['delay', 'endDelay', 'iterationStart', 'iterations']) { t[k] = Number(t[k]); if (Number.isNaN(t[k])) throw new TypeError(`${k} must be a number.`); }
      if (typeof t.duration === 'string' && t.duration !== 'auto') badTime('duration', t.duration);
      if (t.duration !== 'auto' && !((t.duration = Number(t.duration)) >= 0)) badTime('duration', t.duration);
      if (t.iterations < 0) badTime('iterations', t.iterations);
      if (t.iterationStart < 0) badTime('iterationStart', t.iterationStart);
      if (!kDirections.includes(t.direction)) throw new TypeError(`'${t.direction}' is not a direction.`);
      if (!kFills.includes(t.fill)) throw new TypeError(`'${t.fill}' is not a fill.`);
      t.easing = String(t.easing);
      return t;
    };
    const kOf = new WeakMap();   // an effect's: {target, frames, timing, of: its animation}
    class AnimationEffect {
      constructor(key) { if (key !== secret) throw new TypeError('Illegal constructor'); }
      getTiming() { return { ...kOf.get(this).timing }; }
      updateTiming(o = {}) { const e = kOf.get(this); e.timing = timed(e.timing, o); if (e.of) changed(e.of); }
      getComputedTiming() {
        const { timing: t, of } = kOf.get(this), duration = t.duration === 'auto' ? 0 : t.duration, active = duration && t.iterations ? duration * t.iterations : 0;
        const local = of ? of.currentTime : null, fill = t.fill === 'auto' ? 'none' : t.fill;
        let progress = null, currentIteration = null;
        if (local != null) {
          const before = local < t.delay, after = local >= t.delay + active;
          if (before ? fill === 'backwards' || fill === 'both' : !after || fill === 'forwards' || fill === 'both') {
            const whole = (before ? 0 : after ? t.iterations : (local - t.delay) / duration) + t.iterationStart;
            currentIteration = after && whole && whole % 1 === 0 ? whole - 1 : Math.floor(whole);
            progress = whole === Infinity ? 1 : whole - currentIteration;
            const odd = currentIteration % 2 === 1;
            if (t.direction === 'reverse' || (t.direction === 'alternate' && odd) || (t.direction === 'alternate-reverse' && !odd)) progress = 1 - progress;
          }
        }
        return { ...t, fill, duration, activeDuration: active, endTime: Math.max(0, t.delay + active + t.endDelay), localTime: local, progress, currentIteration };
      }
    }
    class KeyframeEffect extends AnimationEffect {
      constructor(target, frames, options) {
        super(secret);
        if (target instanceof KeyframeEffect) { const o = kOf.get(target); kOf.set(this, { ...o, of: null }); return; }
        if (target != null && !(target instanceof Element)) throw new TypeError("The target isn't an element.");
        const o = options == null ? {} : typeof options === 'object' ? options : { duration: options };
        kOf.set(this, { target: target || null, frames: framesOf(frames), timing: timed(kTiming, o), of: null, pseudo: o.pseudoElement || null });
      }
      get target() { return kOf.get(this).target; }
      set target(v) { const e = kOf.get(this), a = e.of; if (a) shown(a, false); e.target = v; if (a) changed(a); }
      get pseudoElement() { return kOf.get(this).pseudo; }
      get composite() { return 'replace'; }
      get iterationComposite() { return 'replace'; }
      getKeyframes() {
        const { frames } = kOf.get(this), at = placed(frames);
        return frames.map((f, i) => ({ offset: f.offset, computedOffset: at[i], easing: f.easing, composite: f.composite, ...Object.fromEntries(f.props) }));
      }
      setKeyframes(frames) { const e = kOf.get(this); e.frames = framesOf(frames); if (e.of) changed(e.of); }
    }
    const S = new WeakMap();   // an animation's: {effect, start, hold, rate, id, done, timer, ready, finished, ...}
    let ids = 0;
    const partsOf = (a) => { const s = S.get(a); return s.effect ? kOf.get(s.effect) : null; };
    const lasts = (a) => {
      const e = partsOf(a);
      if (!e) return 0;
      const t = e.timing, d = t.duration === 'auto' ? 0 : t.duration;
      return Math.max(0, t.delay + (d && t.iterations ? d * t.iterations : 0) + t.endDelay);
    };
    const promised = (s, k) => { s[k] = Promise.withResolvers(); s[k].promise.catch(() => {}); s[k].open = true; };
    // The engine's told how it goes from here; or (not `on`) that it's no longer there.
    const shown = (a, on = true) => {
      const s = S.get(a), e = partsOf(a);
      if (s.told && (!on || s.told !== e?.target)) { motion(s.told, s.id); s.told = null; }
      const cur = a.currentTime;
      if (!on || !e || !e.target || e.pseudo || cur == null || !e.frames.length) return;
      const t = e.timing, at = placed(e.frames), d = t.duration === 'auto' ? 0 : t.duration, rate = Math.abs(s.rate) || 1, back = s.rate < 0;
      const whole = (v) => /^[^{};]*$/.test(v);
      let text = '@keyframes m{';
      e.frames.forEach((f, i) => {
        text += `${at[i] * 100}%{`;
        for (const [k, v] of f.props) if (whole(v)) text += `${kebab(k)}:${v};`;
        if (f.easing !== 'linear' && whole(f.easing)) text += `animation-timing-function:${f.easing};`;
        text += '}';
      });
      // Going backwards is going forwards through it turned round.
      let way = kDirections.indexOf(t.direction), delay = t.delay, far = cur, fill = (t.fill === 'forwards' || t.fill === 'both' ? 1 : 0) | (t.fill === 'backwards' || t.fill === 'both' ? 2 : 0);
      if (back) {
        way = way < 2 ? 1 - way : t.iterations % 2 ? 5 - way : way;
        delay = t.endDelay; far = lasts(a) - cur; fill = (fill & 1) << 1 | fill >> 1;
      }
      motion(e.target, s.id, text + '}', whole(t.easing) ? t.easing : 'linear', d / rate / 1000, delay / rate / 1000, t.iterations, way, fill, s.start == null || !s.rate, far / rate / 1000);
      s.told = e.target;
    };
    const tell = (a, type) => {
      const e = new Event(type);
      e.currentTime = a.currentTime;
      e.timelineTime = now();
      a.dispatchEvent(e);   // (its on<type> too)
    };
    const over = (a) => { const s = S.get(a), c = a.currentTime; return c != null && (s.rate > 0 ? c >= lasts(a) : s.rate < 0 ? c <= 0 : false); };
    // Its last frame stays: what the engine can't move is put in the element's style, and those
    // before it that show nothing any more under it are let go.
    const settled = (a) => {
      const s = S.get(a), e = partsOf(a), c = e && s.effect.getComputedTiming();
      if (!e || !e.target || c.progress == null) { all.delete(a); shown(a, false); return; }
      const last = e.frames[c.progress > 0.5 ? e.frames.length - 1 : 0];
      if (last && e.target.style) for (const [k, v] of last.props) if (!moves(kebab(k))) try { e.target.style.setProperty(kebab(k), v); } catch (_) {}
      const mine = new Set(e.frames.flatMap((f) => [...f.props.keys()]));
      for (const b of [...all]) {
        if (b === a) break;
        const o = partsOf(b);
        if (!o || o.target !== e.target || b.playState !== 'finished' || S.get(b).kept) continue;
        if (o.frames.every((f) => [...f.props.keys()].every((k) => mine.has(k)))) { S.get(b).gone = true; all.delete(b); shown(b, false); queueMicrotask(() => tell(b, 'remove')); }
      }
    };
    const watch = (a) => {
      const s = S.get(a);
      clearTimeout(s.timer);
      s.timer = 0;
      if (s.start == null || !s.rate) return;
      if (over(a)) {
        s.hold = s.rate > 0 ? lasts(a) : 0;
        s.start = null; s.ended = true;
        settled(a);
        if (!s.finished.open) return;
        s.finished.open = false;
        s.finished.resolve(a);
        // (As a microtask, unless it's played again before.)
        const turn = s.turn;
        queueMicrotask(() => { if (s.turn === turn && s.ended) tell(a, 'finish'); });
        return;
      }
      const left = (s.rate > 0 ? lasts(a) - a.currentTime : a.currentTime) / Math.abs(s.rate);
      if (left !== Infinity) s.timer = setTimeout(() => watch(a), Math.min(Math.max(1, Math.ceil(left)), 2 ** 30));
    };
    const changed = (a) => {
      const s = S.get(a);
      if (a.currentTime == null) return;
      if (s.ended && !over(a)) { s.ended = false; s.start = now() - s.hold / s.rate; s.hold = null; if (!s.finished.open) promised(s, 'finished'); }
      if (all.has(a)) shown(a);
      watch(a);
    };
    class Animation extends EventTarget {
      constructor(effect = null, timeline) {
        super();
        const s = { effect: null, start: null, hold: null, rate: 1, id: ++ids, timer: 0, told: null, turn: 0, ended: false, gone: false, kept: false };
        S.set(this, s);
        promised(s, 'finished');
        s.ready = Promise.resolve(this);
        this.id = '';
        this.onfinish = this.oncancel = this.onremove = null;
        this.timeline = timeline === undefined ? document.timeline : timeline;
        if (effect) this.effect = effect;
      }
      get effect() { return S.get(this).effect; }
      set effect(v) {
        const s = S.get(this);
        if (v === s.effect) return;
        if (s.effect) { shown(this, false); kOf.get(s.effect).of = null; }
        if (v) { const e = kOf.get(v); if (e.of) e.of.effect = null; e.of = this; }
        s.effect = v || null;
        changed(this);
      }
      get startTime() { return S.get(this).start; }
      set startTime(v) {
        const s = S.get(this);
        s.turn++;
        if (v == null) { s.hold = this.currentTime; s.start = null; } else { s.start = Number(v); s.hold = null; s.ended = false; all.add(this); }
        if (!s.finished.open) promised(s, 'finished');
        shown(this); watch(this);
      }
      get currentTime() { const s = S.get(this); return s.start != null ? (now() - s.start) * s.rate : s.hold; }
      set currentTime(v) {
        const s = S.get(this);
        if (v == null) { if (this.currentTime != null) throw new TypeError("The time can't be taken away."); return; }
        v = Number(v);
        if (Number.isNaN(v)) throw new TypeError('The time must be a number.');
        const going = s.start != null || s.ended;
        s.turn++; s.ended = false;
        if (going && s.rate) { s.start = now() - v / s.rate; s.hold = null; } else s.hold = v;
        if (!s.finished.open && !over(this)) promised(s, 'finished');
        all.add(this);
        shown(this); watch(this);
      }
      get playbackRate() { return S.get(this).rate; }
      set playbackRate(v) { this.updatePlaybackRate(v); }
      get playState() { const s = S.get(this); return this.currentTime == null ? 'idle' : s.ended || (s.start != null && over(this)) ? 'finished' : s.start == null ? 'paused' : 'running'; }
      get replaceState() { const s = S.get(this); return s.gone ? 'removed' : s.kept ? 'persisted' : 'active'; }
      get pending() { return false; }
      get ready() { return S.get(this).ready; }
      get finished() { return S.get(this).finished.promise; }
      play() {
        const s = S.get(this), end = lasts(this), cur = this.currentTime;
        if (s.rate < 0 && end === Infinity && (cur == null || cur <= 0)) throw new DOMException("It has no end to go back from.", 'InvalidStateError');
        const from = s.rate >= 0 ? (cur == null || cur < 0 || cur >= end ? 0 : cur) : cur == null || cur <= 0 || cur > end ? end : cur;
        s.turn++; s.ended = false; s.gone = false;
        s.start = now() - (s.rate ? from / s.rate : 0); s.hold = null;
        if (!s.rate) { s.start = null; s.hold = from; }
        if (!s.finished.open) promised(s, 'finished');
        all.delete(this); all.add(this);
        shown(this); watch(this);
      }
      pause() {
        const s = S.get(this);
        if (this.playState === 'paused') return;
        const cur = this.currentTime;
        s.turn++; s.ended = false;
        s.hold = cur == null ? (s.rate < 0 ? lasts(this) : 0) : cur; s.start = null;
        if (!s.finished.open) promised(s, 'finished');
        all.add(this);
        shown(this); watch(this);
      }
      finish() {
        const s = S.get(this), end = lasts(this);
        if (!s.rate || (s.rate > 0 && end === Infinity)) throw new DOMException("It has no end to go to.", 'InvalidStateError');
        s.ended = false; s.hold = null;
        s.start = now() - (s.rate > 0 ? end : 0) / s.rate - 0.001;
        all.add(this);
        shown(this); watch(this);
      }
      cancel() {
        const s = S.get(this);
        if (this.currentTime == null) return;
        s.turn++;
        clearTimeout(s.timer);
        if (s.finished.open) s.finished.reject(new DOMException('The animation was cancelled.', 'AbortError'));
        promised(s, 'finished');
        s.start = s.hold = null; s.ended = false;
        all.delete(this);
        shown(this, false);
        queueMicrotask(() => tell(this, 'cancel'));
      }
      updatePlaybackRate(v) {
        const s = S.get(this), cur = this.currentTime;
        v = Number(v);
        if (!Number.isFinite(v)) throw new TypeError('The rate must be a number.');
        const going = s.start != null;
        s.rate = v;
        if (going) { if (v) s.start = now() - cur / v; else { s.start = null; s.hold = cur; } }
        if (cur != null) changed(this);
      }
      reverse() { const s = S.get(this), was = s.rate; s.rate = -was || 0; if (s.start != null && s.rate) { const cur = (now() - s.start) * was; s.start = now() - cur / s.rate; } try { this.play(); } catch (e) { s.rate = was; throw e; } }
      persist() { S.get(this).kept = true; }
      commitStyles() {
        const e = partsOf(this);
        if (!e || !e.target || !e.target.style) throw new DOMException("There's no element to write to.", 'NoModificationAllowedError');
        const seen = getComputedStyle(e.target), keys = new Set(e.frames.flatMap((f) => [...f.props.keys()].map(kebab)));
        const values = [...keys].map((k) => [k, seen.getPropertyValue(k)]);
        for (const [k, v] of values) if (v) e.target.style.setProperty(k, v);
      }
    }
    Element.prototype.animate = function animate(frames, options) {
      const a = new Animation(new KeyframeEffect(this, frames, options));
      if (options && typeof options === 'object' && options.id != null) a.id = String(options.id);
      a.play();
      return a;
    };
    const those = (is) => [...all].filter((a) => { const e = partsOf(a), s = a.playState; return e && e.target && is(e.target) && s !== 'idle' && !(s === 'finished' && e.timing.fill !== 'forwards' && e.timing.fill !== 'both'); });
    Element.prototype.getAnimations = function getAnimations(o) { return those((t) => t === this || (o && o.subtree && this.contains(t))); };
    if (typeof Document === 'function') {
      Document.prototype.getAnimations = function getAnimations() { return those((t) => t.ownerDocument === this && t.isConnected); };
      const line = new DocumentTimeline();
      Object.defineProperty(Document.prototype, 'timeline', { get() { return line; }, configurable: true, enumerable: true });
    }
    for (const C of [Animation, AnimationEffect, KeyframeEffect, DocumentTimeline]) {
      Object.defineProperty(C.prototype, Symbol.toStringTag, { value: C.name, configurable: true });
      Object.defineProperty(global, C.name, { value: C, writable: true, configurable: true });
    }
  }

  // The element that scrolls the page: <html>, or <body> in quirks mode.
  if (typeof Document === 'function' && !('scrollingElement' in Document.prototype)) {
    Object.defineProperty(Document.prototype, 'scrollingElement', {
      get() { return this.compatMode === 'BackCompat' ? (this.body || null) : (this.documentElement || null); },
      configurable: true, enumerable: true,
    });
  }

  // An input's list: the <datalist> its list attribute names, in its own tree, or null
  // (libreoffice.org's language picker read list.id, and its script stopped there).
  if (typeof HTMLInputElement === 'function' && !('list' in HTMLInputElement.prototype)) {
    Object.defineProperty(HTMLInputElement.prototype, 'list', {
      get() {
        const id = this.getAttribute('list');
        if (!id) return null;
        const root = this.getRootNode();
        const found = root && typeof root.getElementById === 'function' ? root.getElementById(id) : document.getElementById(id);
        return found && found.localName === 'datalist' ? found : null;
      },
      configurable: true, enumerable: true,
    });
  }

  const inputNumbers = {};   // what an <input>'s value is as a number, by its type (further on)

  // How long a drawn line is, and where a point along it lies: pages draw a line in by its
  // stroke-dasharray, as long as itself.
  if (typeof SVGGeometryElement === 'function' && !SVGGeometryElement.prototype.getTotalLength) {
    const made = new WeakMap(), num = (e, name) => parseFloat(e.getAttribute(name)) || 0;
    const asPath = (e) => {
      const n = (name) => num(e, name);
      const round = (cx, cy, rx, ry) => rx > 0 && ry > 0 ? `M${cx + rx} ${cy}A${rx} ${ry} 0 0 1 ${cx} ${cy + ry}A${rx} ${ry} 0 0 1 ${cx - rx} ${cy}A${rx} ${ry} 0 0 1 ${cx} ${cy - ry}A${rx} ${ry} 0 0 1 ${cx + rx} ${cy}Z` : '';
      switch (e.localName) {
        case 'path': return e.getAttribute('d') ?? '';
        case 'line': return `M${n('x1')} ${n('y1')}L${n('x2')} ${n('y2')}`;
        case 'polyline': case 'polygon': { const p = e.getAttribute('points') ?? ''; return p.trim() ? 'M' + p + (e.localName === 'polygon' ? 'Z' : '') : ''; }
        case 'circle': return round(n('cx'), n('cy'), n('r'), n('r'));
        case 'ellipse': return round(n('cx'), n('cy'), n('rx'), n('ry'));
        case 'rect': {
          const x = n('x'), y = n('y'), w = n('width'), h = n('height');
          if (!(w > 0 && h > 0)) return '';
          let rx = e.hasAttribute('rx') ? n('rx') : n('ry'), ry = e.hasAttribute('ry') ? n('ry') : rx;
          rx = Math.min(rx, w / 2); ry = Math.min(ry, h / 2);
          if (!(rx > 0 && ry > 0)) return `M${x} ${y}H${x + w}V${y + h}H${x}Z`;
          const a = (dx, dy) => `a${rx} ${ry} 0 0 1 ${dx} ${dy}`;
          return `M${x + rx} ${y}H${x + w - rx}${a(rx, ry)}V${y + h - ry}${a(-rx, ry)}H${x + rx}${a(-rx, -ry)}V${y + ry}${a(rx, -ry)}Z`;
        }
      }
      return '';
    };
    // Its straight pieces: [x1, y1, x2, y2, how far along it starts].
    const pieces = (e) => {
      const d = asPath(e), was = made.get(e);
      if (was && was.d === d) return was;
      const flat = e['[[pathPoints]]'](d), out = { d, list: [], length: 0, start: flat.length > 2 ? [flat[1], flat[2]] : [0, 0] };
      for (let i = 0; i < flat.length;) {
        const n = flat[i++];
        for (let k = 1; k < n; k++) {
          const at = i + 2 * k, [x1, y1, x2, y2] = [flat[at - 2], flat[at - 1], flat[at], flat[at + 1]], len = Math.hypot(x2 - x1, y2 - y1);
          if (len) out.list.push([x1, y1, x2, y2, out.length]);
          out.length += len;
        }
        i += 2 * n;
      }
      made.set(e, out);
      return out;
    };
    // The box round what's drawn, in the element's own units: a chart measures its labels
    // and its lines by it (d3).
    const matrixOf = (e) => {
      let m = [1, 0, 0, 1, 0, 0];
      const mul = (a, b) => [a[0] * b[0] + a[2] * b[1], a[1] * b[0] + a[3] * b[1], a[0] * b[2] + a[2] * b[3], a[1] * b[2] + a[3] * b[3], a[0] * b[4] + a[2] * b[5] + a[4], a[1] * b[4] + a[3] * b[5] + a[5]];
      for (const [, what, given] of (e.getAttribute('transform') ?? '').matchAll(/(\w+)\s*\(([^)]*)\)/g)) {
        const v = (given.match(/[-+]?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?/gi) ?? []).map(Number), [a = 0, b, c = 0] = v, r = a * Math.PI / 180;
        if (what === 'matrix' && v.length === 6) m = mul(m, v);
        else if (what === 'translate') m = mul(m, [1, 0, 0, 1, a, b ?? 0]);
        else if (what === 'scale') m = mul(m, [a, 0, 0, b ?? a, 0, 0]);
        else if (what === 'rotate') m = mul(mul(mul(m, [1, 0, 0, 1, b ?? 0, c]), [Math.cos(r), Math.sin(r), -Math.sin(r), Math.cos(r), 0, 0]), [1, 0, 0, 1, -(b ?? 0), -c]);
        else if (what === 'skewX') m = mul(m, [1, 0, Math.tan(r), 1, 0, 0]);
        else if (what === 'skewY') m = mul(m, [1, Math.tan(r), 0, 1, 0, 0]);
      }
      return m;
    };
    let pen;
    const around = (points) => {
      if (!points.length) return null;
      let [l, t] = points[0], [r, b] = points[0];
      for (const [x, y] of points) { l = Math.min(l, x); t = Math.min(t, y); r = Math.max(r, x); b = Math.max(b, y); }
      return [l, t, r, b];
    };
    const boxOf = (e, deep = 0) => {
      const n = (name) => num(e, name);
      if (e instanceof SVGGeometryElement) {
        const { list, start } = pieces(e);
        return asPath(e) ? around([start, ...list.flatMap(([x1, y1, x2, y2]) => [[x1, y1], [x2, y2]])]) : null;
      }
      switch (e.localName) {
        case 'image': case 'foreignObject': return [n('x'), n('y'), n('x') + n('width'), n('y') + n('height')];
        case 'text': case 'tspan': case 'textPath': {
          const text = e.textContent.replace(/\s+/g, ' ').trim();
          if (!text) return null;
          const style = getComputedStyle(e), size = parseFloat(style.fontSize) || 16;
          pen ??= document.createElement('canvas').getContext('2d');
          pen.font = `${style.fontWeight || 'normal'} ${size}px ${style.fontFamily || 'sans-serif'}`;
          const m = pen.measureText(text), w = m.width, up = m.fontBoundingBoxAscent, down = m.fontBoundingBoxDescent;
          const anchor = style.textAnchor || e.getAttribute('text-anchor') || 'start', from = e.hasAttribute('x') || !e.parentElement ? e : e.parentElement;
          const x = num(from, 'x') + n('dx') - (anchor === 'middle' ? w / 2 : anchor === 'end' ? w : 0), y = num(e.hasAttribute('y') ? e : from, 'y') + n('dy');
          return [x, y - up, x + w, y + down];
        }
        case 'defs': case 'clipPath': case 'mask': case 'marker': case 'pattern': case 'symbol': case 'title': case 'desc': case 'style': case 'linearGradient': case 'radialGradient': case 'filter': return null;
      }
      if (deep > 64) return null;
      const points = [];
      for (const c of e.children) {
        const b = c instanceof SVGElement && boxOf(c, deep + 1);
        if (!b) continue;
        const m = matrixOf(c), dx = c.localName === 'svg' || c.localName === 'use' ? num(c, 'x') : 0, dy = dx || c.localName === 'svg' || c.localName === 'use' ? num(c, 'y') : 0;
        for (const [x, y] of [[b[0], b[1]], [b[2], b[1]], [b[0], b[3]], [b[2], b[3]]])
          points.push([m[0] * (x + dx) + m[2] * (y + dy) + m[4], m[1] * (x + dx) + m[3] * (y + dy) + m[5]]);
      }
      return around(points);
    };
    const drawn = (global.SVGGraphicsElement ?? SVGElement).prototype;
    if (!drawn.getBBox) Object.defineProperty(drawn, 'getBBox', { value: { getBBox() {
      const b = boxOf(this) ?? [0, 0, 0, 0];
      return new DOMRect(b[0], b[1], b[2] - b[0], b[3] - b[1]);
    } }.getBBox, writable: true, enumerable: true, configurable: true });
    // width.baseVal.value and its like, of those that have such a length.
    for (const name of ['x', 'y', 'width', 'height', 'cx', 'cy', 'r', 'rx', 'ry', 'x1', 'y1', 'x2', 'y2'])
      if (!(name in SVGElement.prototype)) Object.defineProperty(SVGElement.prototype, name, { get() {
        const e = this, whole = e.localName === 'svg' && (name === 'width' || name === 'height');
        const length = {
          get value() {
            const said = e.getAttribute(name);
            return whole && (said === null || said.trim().endsWith('%')) ? e.getBoundingClientRect()[name] : parseFloat(said) || 0;
          },
          set value(v) { e.setAttribute(name, String(+v || 0)); },
          get valueInSpecifiedUnits() { return parseFloat(e.getAttribute(name)) || 0; },
          get valueAsString() { return e.getAttribute(name) ?? '0'; }, set valueAsString(v) { e.setAttribute(name, v); }, unitType: 1,
        };
        return { baseVal: length, animVal: length };
      }, enumerable: true, configurable: true });
    const G = SVGGeometryElement.prototype;
    for (const [name, value] of Object.entries({
      getTotalLength() { return pieces(this).length; },
      getPointAtLength(distance) {
        const { list, length, start } = pieces(this), at = Math.min(Math.max(+distance || 0, 0), length);
        if (!list.length) return new DOMPoint(...start);
        let lo = 0, hi = list.length - 1;
        while (lo < hi) { const m = (lo + hi + 1) >> 1; if (list[m][4] <= at) lo = m; else hi = m - 1; }
        const [x1, y1, x2, y2, from] = list[lo], len = Math.hypot(x2 - x1, y2 - y1), k = (at - from) / len;
        return new DOMPoint(x1 + (x2 - x1) * k, y1 + (y2 - y1) * k);
      },
    })) Object.defineProperty(G, name, { value, writable: true, enumerable: true, configurable: true });
  }

  // innerHTML by its newer names, and a node moved within its parent.
  if (typeof Element === 'function') {
    const add = (P, name, value) => { if (P && !(name in P)) Object.defineProperty(P, name, { value, writable: true, enumerable: true, configurable: true }); };
    for (const P of [Element.prototype, typeof ShadowRoot === 'function' ? ShadowRoot.prototype : null]) {
      add(P, 'getHTML', function getHTML() { return this.innerHTML; });
      add(P, 'setHTMLUnsafe', function setHTMLUnsafe(html) { this.innerHTML = html; });
    }
    // An element's own markup set: what it says takes the element's place.
    const whole = Object.getOwnPropertyDescriptor(Element.prototype, 'outerHTML');
    if (whole && !whole.set) Object.defineProperty(Element.prototype, 'outerHTML', { get: whole.get, set: { outerHTML(html) {
      if (!this.parentNode) return;
      if (this.parentNode.nodeType === 9) throw new DOMException('the document\'s own element can\'t be replaced', 'NoModificationAllowedError');
      this.insertAdjacentHTML('beforebegin', html === null ? '' : String(html));
      this.remove();
    } }.outerHTML, enumerable: true, configurable: true });
    // Texts beside each other made one, and empty ones taken out (editors do it all the time).
    Object.defineProperty(Node.prototype, 'normalize', { value: { normalize() {
      const todo = [this];
      while (todo.length) {
        let c = todo.pop().firstChild;
        while (c) {
          let next = c.nextSibling;
          if (c.nodeType === 3 && !c.data) c.remove();
          else if (c.nodeType === 3) {
            let more = '';
            for (let after; next && next.nodeType === 3; next = after) { after = next.nextSibling; more += next.data; next.remove(); }
            if (more) c.data += more;
          } else todo.push(c);
          c = next;
        }
      }
    } }.normalize, writable: true, enumerable: true, configurable: true });
    for (const P of [Element.prototype, Document.prototype, DocumentFragment.prototype])
      add(P, 'moveBefore', function moveBefore(node, before) { this.insertBefore(node, before ?? null); });
  }

  // Constraint validation: validity, setCustomValidity, checkValidity, for the form
  // controls, and ElementInternals for form-associated custom elements.
  if (typeof Element === 'function' && typeof HTMLInputElement === 'function' && !HTMLInputElement.prototype.setCustomValidity) {
    const custom = new WeakMap();
    const flagNames = ['valueMissing', 'typeMismatch', 'patternMismatch', 'tooLong', 'tooShort', 'rangeUnderflow',
                       'rangeOverflow', 'stepMismatch', 'badInput', 'customError'];
    class ValidityState {
      constructor(flags) { for (const n of flagNames) Object.defineProperty(this, n, { value: !!flags[n], enumerable: true }); }
      get valid() { return !flagNames.some(n => this[n]); }
    }
    global.ValidityState = ValidityState;
    const barred = (el) => el.disabled || el.localName !== 'fieldset' && el.matches(':disabled') || el.hasAttribute('readonly') && el.localName !== 'select' ||
      (el.localName === 'input' && ['hidden', 'reset', 'button'].includes(el.type)) ||
      el.localName === 'button' && el.type !== 'submit' || el.localName === 'fieldset' || el.localName === 'output' ||
      !!el.closest('datalist');
    const flagsOf = (el) => {
      const f = { customError: !!custom.get(el) };
      if (barred(el)) return f;
      const v = el.localName === 'select' || el.localName === 'textarea' || el.localName === 'input' ? String(el.value ?? '') : '';
      const type = el.localName === 'input' ? el.type : '';
      if (el.hasAttribute('required')) {
        if (type === 'checkbox' || type === 'radio') {
          if (type === 'checkbox') f.valueMissing = !el.checked;
          else {
            const name = el.name, scope = el.form || el.getRootNode();
            f.valueMissing = !(name ? Array.from(scope.querySelectorAll('input[type=radio]')).some(r => r.name === name && r.checked) : el.checked);
          }
        } else if (el.localName !== 'button') {
          f.valueMissing = v === '';
        }
      }
      if (v !== '') {
        if (type === 'email') f.typeMismatch = !v.split(el.multiple ? ',' : '\u0000').every(x => /^[^@\s]+@[^@\s]+$/.test(x.trim()));
        if (type === 'url') { try { new URL(v); } catch (e) { f.typeMismatch = true; } }
        const pattern = el.getAttribute('pattern');
        if (pattern !== null && ['text', 'search', 'url', 'tel', 'email', 'password'].includes(type)) {
          try { f.patternMismatch = !new RegExp('^(?:' + pattern + ')$', 'v').test(v); }
          catch (e) { try { f.patternMismatch = !new RegExp('^(?:' + pattern + ')$', 'u').test(v); } catch (e2) {} }
        }
        const max = el.getAttribute('maxlength'), min = el.getAttribute('minlength');
        if (max !== null && /^\d+$/.test(max) && v.length > +max) f.tooLong = true;
        if (min !== null && /^\d+$/.test(min) && v.length < +min) f.tooShort = true;
        const number = inputNumbers.of && Object.hasOwn(inputNumbers.of, type) ? inputNumbers.of[type] : null;
        if (number) {
          const at = (name) => { const a = el.getAttribute(name); return a ? number(a) : NaN; }, n = number(v), lo = at('min'), hi = at('max');
          if (Number.isNaN(n)) f.badInput = true;
          else {
            if (n < lo) f.rangeUnderflow = true;
            if (n > hi) f.rangeOverflow = true;
            const given = el.getAttribute('step');
            if (!given || given.toLowerCase() !== 'any') {
              const by = (Number(given) > 0 ? Number(given) : inputNumbers.usual[type] || 1) * inputNumbers.unit[type], from = Number.isNaN(lo) ? at('value') || 0 : lo;
              const off = (n - from) / by;
              if (Math.abs(off - Math.round(off)) > 1e-7) f.stepMismatch = true;
            }
          }
        }
      }
      return f;
    };
    const message = (el, f) => {
      if (f.customError) return custom.get(el);
      if (f.valueMissing) return 'Please fill out this field.';
      if (f.typeMismatch) return el.type === 'email' ? 'Please enter an email address.' : 'Please enter a URL.';
      if (f.patternMismatch) return 'Please match the requested format.';
      if (f.tooLong || f.tooShort) return 'Please use the requested length.';
      if (f.rangeUnderflow || f.rangeOverflow) return 'Please enter a value in range.';
      if (f.badInput) return el.type === 'number' || el.type === 'range' ? 'Please enter a number.' : 'Please enter a valid value.';
      if (f.stepMismatch) return 'Please enter a valid value.';
      return '';
    };
    const check = (el) => {
      const ok = new ValidityState(flagsOf(el)).valid;
      if (!ok) el.dispatchEvent(new Event('invalid', { cancelable: true }));
      return ok;
    };
    const controls = ['HTMLInputElement', 'HTMLSelectElement', 'HTMLTextAreaElement', 'HTMLButtonElement',
                      'HTMLFieldSetElement', 'HTMLOutputElement', 'HTMLObjectElement'];
    for (const name of controls) {
      const C = global[name];
      if (typeof C !== 'function') continue;
      const P = C.prototype;
      P.setCustomValidity = function setCustomValidity(msg) {
        custom.set(this, String(msg));
        this['[[refused]]']?.(String(msg) !== '');   // (for :invalid)
      };
      Object.defineProperty(P, 'validity', { get() { return new ValidityState(flagsOf(this)); }, configurable: true, enumerable: true });
      Object.defineProperty(P, 'validationMessage', { get() { return barred(this) ? '' : message(this, flagsOf(this)); }, configurable: true, enumerable: true });
      Object.defineProperty(P, 'willValidate', { get() { return !barred(this); }, configurable: true, enumerable: true });
      P.checkValidity = function checkValidity() { return check(this); };
      P.reportValidity = function reportValidity() { return check(this); };
    }
    if (typeof HTMLFormElement === 'function') {
      const all = (form) => {
        let ok = true;
        for (const el of Array.from(form.elements)) if (typeof el.checkValidity === 'function' && !el.checkValidity()) ok = false;
        return ok;
      };
      // Asked when a form is to be sent. (A length only counts for what's been typed.)
      Object.defineProperty(HTMLFormElement.prototype, '[[refused fields]]', { value() {
        let first = null, any = false;
        for (const el of Array.from(this.elements)) {
          let f = null;
          if (typeof el.setCustomValidity === 'function') {
            f = flagsOf(el);
            f.tooLong = false;
            if (f.tooShort && el.value === el.defaultValue) f.tooShort = false;
            if (new ValidityState(f).valid) continue;
          } else if (typeof el.checkValidity !== 'function' || el.checkValidity()) continue;
          any = true;
          if (f && el.dispatchEvent(new Event('invalid', { cancelable: true })) && !first) first = { field: el, why: message(el, f) };
        }
        return any ? first || { field: null, why: '' } : null;
      } });
      HTMLFormElement.prototype.checkValidity = function checkValidity() { return all(this); };
      HTMLFormElement.prototype.reportValidity = function reportValidity() { return all(this); };
    }
    // ElementInternals: what a form-associated custom element tells its form.
    class ElementInternals {
      #el; #flags = {}; #message = '';
      constructor(el) { this.#el = el; this.states = new Set(); }
      get shadowRoot() { return this.#el.shadowRoot; }
      get form() {
        const id = this.#el.getAttribute('form'), named = id !== null ? this.#el.getRootNode().getElementById?.(id) : null;
        return id !== null ? (named && named.localName === 'form' ? named : null) : this.#el.closest('form');
      }
      get labels() { return this.#el.id ? Array.from(document.querySelectorAll('label[for="' + CSS.escape(this.#el.id) + '"]')) : []; }
      get willValidate() { return true; }
      get validity() { return new ValidityState(this.#flags); }
      get validationMessage() { return this.#message; }
      setFormValue(value) {
        // (As it is now: what a FormData gets later isn't of it.)
        if (value instanceof FormData) { const f = new FormData(); f._entries = value._entries.map(e => e.slice()); value = f; }
        const el = this.#el, own = this;
        controlValues.set(el, { value: value === null || value === undefined || value instanceof FormData || value instanceof Blob ? value : String(value), get form() { return own.form; } });
        anyControlValue = true;
      }
      setValidity(flags, message) {
        this.#flags = Object.assign({}, flags || {});
        this.#message = message === undefined ? '' : String(message);
      }
      checkValidity() {
        const ok = new ValidityState(this.#flags).valid;
        if (!ok) this.#el.dispatchEvent(new Event('invalid', { cancelable: true }));
        return ok;
      }
      reportValidity() { return this.checkValidity(); }
    }
    global.ElementInternals = ElementInternals;
    if (typeof HTMLElement === 'function' && !HTMLElement.prototype.attachInternals) {
      const attached = new WeakSet();
      HTMLElement.prototype.attachInternals = function attachInternals() {
        if (attached.has(this)) throw new DOMException('ElementInternals already attached', 'NotSupportedError');
        attached.add(this);
        return new ElementInternals(this);
      };
    }
  }

  // DOMTokenList (classList): iterable, as a list of its tokens.
  {
    const proto = Object.getPrototypeOf(document.createElement('div').classList);
    const tokens = list => Array.prototype.slice.call(list, 0, list.length);
    Object.defineProperty(proto, Symbol.iterator, { value() { return tokens(this)[Symbol.iterator](); }, writable: true, configurable: true });
    proto.values = function () { return tokens(this).values(); };
    proto.keys = function () { return tokens(this).keys(); };
    proto.entries = function () { return tokens(this).entries(); };
    proto.forEach = function (cb, thisArg) { tokens(this).forEach((v, i) => cb.call(thisArg, v, i, this)); };
  }

  // <select> and <option>, over the element's attributes and selectedIndex (which goes
  // through the page's form state).
  if (typeof HTMLSelectElement === 'function' && typeof HTMLOptionElement === 'function') {
    const def = (proto, name, get, set) => Object.defineProperty(proto, name, { get, set, configurable: true, enumerable: true });
    const S = HTMLSelectElement.prototype, O = HTMLOptionElement.prototype;
    let plain = null;
    for (let p = S; p && !plain; p = Object.getPrototypeOf(p)) plain = Object.getOwnPropertyDescriptor(p, 'options')?.get;
    const optionsOf = (s) => plain.call(s);
    const ownerSelect = o => {
      let p = o.parentNode;
      if (p && p.localName === 'optgroup') p = p.parentNode;
      return p && p.localName === 'select' ? p : null;
    };
    const collapse = t => String(t).replace(/[ \t\n\f\r]+/g, ' ').trim();
    def(O, 'text', function () { return collapse(this.textContent); }, function (v) { this.textContent = String(v); });
    def(O, 'label', function () { return this.hasAttribute('label') ? this.getAttribute('label') : this.text; },
        function (v) { this.setAttribute('label', String(v)); });
    def(O, 'value', function () { return this.hasAttribute('value') ? this.getAttribute('value') : this.text; },
        function (v) { this.setAttribute('value', String(v)); });
    def(O, 'defaultSelected', function () { return this.hasAttribute('selected'); },
        function (v) { if (v) this.setAttribute('selected', ''); else this.removeAttribute('selected'); });
    def(O, 'index', function () { const s = ownerSelect(this); return s ? optionsOf(s).indexOf(this) : 0; });
    def(O, 'form', function () { const s = ownerSelect(this); return s ? s.form : null; });
    def(O, 'selected', function () {
      const s = ownerSelect(this);
      return s ? s['[[chosen]]'](this) : this.hasAttribute('selected');
    }, function (v) {
      const s = ownerSelect(this);
      if (!s) { this.defaultSelected = v; return; }
      s['[[chosen]]'](this, !!v);
    });
    def(S, 'length', function () { return optionsOf(this).length; }, function (v) { this.options.length = v; });
    def(S, 'selectedOptions', function () { return Array.prototype.filter.call(optionsOf(this), o => o.selected); });
    S.item = function (i) { return optionsOf(this)[i >>> 0] || null; };
    S.namedItem = function (name) {
      return Array.prototype.find.call(optionsOf(this), o => o.id === name || o.getAttribute('name') === name) || null;
    };
    // (The chosen one stays so where others come or go before it.)
    const keeping = (select, change) => {
      if (select.multiple) { change(); return; }   // (each stays as it was)
      const chosen = optionsOf(select)[select.selectedIndex];
      change();
      const at = chosen ? optionsOf(select).indexOf(chosen) : -1;
      if (at >= 0 && at !== select.selectedIndex) select.selectedIndex = at;
    };
    S.add = function (element, before) {
      let ref = null;
      if (typeof before === 'number') ref = optionsOf(this)[before] || null;
      else if (before != null) ref = before;
      keeping(this, () => { if (ref) ref.parentNode.insertBefore(element, ref); else this.appendChild(element); });
      if (element.localName === 'option' && element.hasAttribute('selected')) element.selected = true;
    };
    const removeNode = Element.prototype.remove;
    S.remove = function (index) {
      if (arguments.length === 0) return removeNode.call(this);
      const o = optionsOf(this)[index];
      if (o) keeping(this, () => removeNode.call(o));
    };
    global.Option = function Option(text, value, defaultSelected, selected) {
      if (!new.target) throw new TypeError("Constructor Option requires 'new'");
      const o = document.createElement('option');
      if (text !== undefined && text !== '') o.text = text;
      if (value !== undefined) o.value = value;
      if (defaultSelected) o.defaultSelected = true;
      if (selected) o.setAttribute('selected', '');
      return o;
    };
    global.Option.prototype = O;
    // options: a list that's written to, as pages fill one ("options.length = 0", then
    // "options[options.length] = new Option(...)").
    const owners = new WeakMap(), L = Object.create(Object.getPrototypeOf(optionsOf(document.createElement('select'))));
    for (const [name, value] of Object.entries({
      add(element, before) { owners.get(this).add(element, before); },
      remove(index) { owners.get(this).remove(index); },
      item(i) { return this[i >>> 0] || null; },
      namedItem(name) { return owners.get(this).namedItem(name); },
    })) Object.defineProperty(L, name, { value, writable: true, configurable: true });
    Object.defineProperty(L, 'selectedIndex', { get() { return owners.get(this)?.selectedIndex; }, set(v) { owners.get(this).selectedIndex = v; }, configurable: true });
    Object.defineProperty(L, Symbol.toStringTag, { value: 'HTMLOptionsCollection', configurable: true });
    const setOption = (select, k, v) => {
      if (k === 'selectedIndex') { select.selectedIndex = v; return; }
      const now = optionsOf(select);
      if (k === 'length') {
        v >>>= 0;
        for (let i = now.length - 1; i >= v; --i) now[i].remove();
        for (let i = now.length; i < v && i < 100000; ++i) select.appendChild(document.createElement('option'));
        return;
      }
      const old = now[+k];
      if (v === null || v === undefined) { if (old) select.remove(+k); return; }
      if (!(v instanceof HTMLOptionElement)) throw new TypeError("That isn't an <option>.");
      if (old) old.parentNode.replaceChild(v, old);
      else {
        for (let i = now.length; i < +k && i < 100000; ++i) select.appendChild(document.createElement('option'));
        select.appendChild(v);
      }
      if (v.hasAttribute('selected')) v.selected = true;
    };
    def(S, 'options', function () {
      const select = this, l = liveNamed(select, 'options', () => optionsOf(select),
        { methods: L, named: (items, k) => items.find((o) => o.id === k || o.getAttribute('name') === k), set: (k, v) => setOption(select, k, v) });
      owners.set(l, select);
      return l;
    }, function () {});
  }
  if (typeof HTMLImageElement === 'function') {
    global.Image = function Image(width, height) {
      if (!new.target) throw new TypeError("Constructor Image requires 'new'");
      const img = document.createElement('img');
      if (width !== undefined) img.setAttribute('width', String(width >>> 0));
      if (height !== undefined) img.setAttribute('height', String(height >>> 0));
      return img;
    };
    global.Image.prototype = HTMLImageElement.prototype;
    // decode(): when the picture is here (or can't be). OpenLayers draws a map tile
    // when it resolves; resolving at once drew nothing, and never again.
    Object.defineProperty(HTMLImageElement.prototype, 'decode', {
      configurable: true, writable: true,
      value: function decode() {
        const img = this;
        return new Promise((resolve, reject) => {
          const broken = () => reject(new global.DOMException('The source image cannot be decoded.', 'EncodingError'));
          if (!img.getAttribute('src') && !img.getAttribute('srcset')) return broken();
          if (img.complete) return img.naturalWidth > 0 ? resolve() : broken();
          const done = (ok) => () => {
            img.removeEventListener('load', onLoad);
            img.removeEventListener('error', onError);
            ok ? resolve() : broken();
          };
          const onLoad = done(true), onError = done(false);
          img.addEventListener('load', onLoad);
          img.addEventListener('error', onError);
        });
      },
    });
  }
  // WebAssembly from a fetch: its bytes, then as from them.
  if (typeof WebAssembly === 'object') {
    const bytesOf = async (source) => {
      const r = await source;
      if (typeof Response === 'function' && !(r instanceof Response)) throw new TypeError('WebAssembly: not a Response');
      if (!r.ok) throw new TypeError('WebAssembly: the response was ' + r.status);
      return r.arrayBuffer();
    };
    WebAssembly.compileStreaming = async (source) => WebAssembly.compile(await bytesOf(source));
    WebAssembly.instantiateStreaming = async (source, imports) => WebAssembly.instantiate(await bytesOf(source), imports);
  }

  // <video> and <audio>: played by the browser (__xwebMedia), which says what became of
  // them (__xwebMediaEvent). Paused until play(), or autoplay; the events in their order.
  if (typeof HTMLMediaElement === 'function') {
    const media = global.__xwebMedia, mediaState = global.__xwebMediaState, task = queueTask;
    delete global.__xwebMedia; delete global.__xwebMediaState;
    const states = new WeakMap();
    const S = el => {
      let s = states.get(el);
      if (!s) states.set(el, s = { paused: true, muted: null, volume: 1, rate: 1, defaultRate: 1, waiting: [], error: null, started: false });
      return s;
    };
    const info = el => mediaState(el) || [false, false, NaN, 0, 0, 0];
    const fire = (el, type) => el.dispatchEvent(new Event(type));
    const later = (el, type) => task(() => fire(el, type));
    const P = HTMLMediaElement.prototype;
    const def = (name, get, set) => Object.defineProperty(P, name, { get, set, configurable: true, enumerable: true });
    const flag = (name, attr) => def(name, function () { return this.hasAttribute(attr); }, function (v) { if (v) this.setAttribute(attr, ''); else this.removeAttribute(attr); });
    const ranges = n => Object.freeze({ length: n > 0 ? 1 : 0, start(i) { if (i !== 0 || !(n > 0)) throw domException('Index out of range', 'IndexSizeError'); return 0; },
                                        end(i) { if (i !== 0 || !(n > 0)) throw domException('Index out of range', 'IndexSizeError'); return n; } });
    for (const [k, v] of [['NETWORK_EMPTY', 0], ['NETWORK_IDLE', 1], ['NETWORK_LOADING', 2], ['NETWORK_NO_SOURCE', 3], ['HAVE_NOTHING', 0], ['HAVE_METADATA', 1],
                          ['HAVE_CURRENT_DATA', 2], ['HAVE_FUTURE_DATA', 3], ['HAVE_ENOUGH_DATA', 4]]) { HTMLMediaElement[k] = v; P[k] = v; }
    def('paused', function () { return S(this).paused; });
    def('ended', function () { return info(this)[1]; });
    def('duration', function () { const i = info(this); return i[0] ? i[2] : NaN; });
    def('currentTime', function () { const i = info(this), s = S(this); return !i[0] && s.pendingTime !== undefined ? s.pendingTime : i[3]; }, function (t) {
      t = Number(t);
      if (!isFinite(t)) throw new TypeError('The provided double value is non-finite.');
      S(this).pendingTime = t;
      media(this, 'seek', t); later(this, 'seeking'); later(this, 'timeupdate'); later(this, 'seeked');
    });
    def('readyState', function () { return info(this)[0] ? 4 : 0; });
    def('networkState', function () { return info(this)[0] ? 1 : S(this).error ? 3 : S(this).started ? 2 : 0; });
    def('seeking', function () { return false; });
    def('error', function () { return S(this).error; });
    def('buffered', function () { const i = info(this); return ranges(i[0] ? i[2] : 0); });
    def('seekable', function () { const i = info(this); return ranges(i[0] ? i[2] : 0); });
    def('played', function () { return ranges(info(this)[3]); });
    def('currentSrc', function () {
      if (this.getAttribute('src')) return this.src;
      for (const s of this.children) if (s.localName === 'source' && s.getAttribute('src') && (!s.type || this.canPlayType(s.type))) return s.src;
      return '';
    });
    def('muted', function () { const s = S(this); return s.muted === null ? this.hasAttribute('muted') : s.muted; },
        function (v) { const was = this.muted; S(this).muted = !!v; media(this, 'muted', v ? 1 : 0); if (was !== !!v) later(this, 'volumechange'); });
    flag('defaultMuted', 'muted');
    def('volume', function () { return S(this).volume; }, function (v) {
      v = Number(v);
      if (!(v >= 0 && v <= 1)) throw domException("The volume provided (" + v + ") is outside the range [0, 1].", 'IndexSizeError');
      if (S(this).volume !== v) { S(this).volume = v; media(this, 'volume', v); later(this, 'volumechange'); }
    });
    def('playbackRate', function () { return S(this).rate; }, function (v) { v = Number(v); S(this).rate = v; media(this, 'rate', v); later(this, 'ratechange'); });
    def('defaultPlaybackRate', function () { return S(this).defaultRate; }, function (v) { S(this).defaultRate = Number(v); });
    def('preservesPitch', function () { return true; }, function () {});
    for (const [name, attr] of [['autoplay', 'autoplay'], ['controls', 'controls'], ['loop', 'loop']]) flag(name, attr);
    def('preload', function () { const v = (this.getAttribute('preload') || '').toLowerCase(); return v === 'none' || v === 'metadata' ? v : 'auto'; },
        function (v) { this.setAttribute('preload', String(v)); });
    def('crossOrigin', function () { return this.getAttribute('crossorigin'); }, function (v) { if (v === null) this.removeAttribute('crossorigin'); else this.setAttribute('crossorigin', String(v)); });
    // Text tracks (captions, chapters, a player's metadata cues): kept, not drawn yet.
    const cueSlots = new WeakMap(), trackSlots = new WeakMap();
    const listOf = (items, extra) => {
      const list = Object.assign(Object.create(extra.proto), { _items: items });
      return list;
    };
    class TextTrackCueList {
      constructor() { throw new TypeError('Illegal constructor'); }
      get length() { return this._items.length; }
      getCueById(id) { return this._items.find(c => c.id === String(id)) || null; }
      [Symbol.iterator]() { return this._items[Symbol.iterator](); }
    }
    const cueList = (items) => new Proxy(listOf(items, { proto: TextTrackCueList.prototype }), {
      get(t, k, r) { if (typeof k === 'string' && /^(0|[1-9]\d*)$/.test(k)) return t._items[+k]; return Reflect.get(t, k, r); },
      has(t, k) { if (typeof k === 'string' && /^(0|[1-9]\d*)$/.test(k)) return +k < t._items.length; return Reflect.has(t, k); },
    });
    class TextTrackCue extends EventTarget {
      constructor(startTime, endTime) {
        super();
        if (new.target === TextTrackCue) throw new TypeError('Illegal constructor');
        cueSlots.set(this, { track: null });
        this.id = ''; this.startTime = Number(startTime); this.endTime = Number(endTime); this.pauseOnExit = false;
        this.onenter = null; this.onexit = null;
      }
      get track() { return (cueSlots.get(this) || {}).track || null; }
    }
    class VTTCue extends TextTrackCue {
      constructor(startTime, endTime, text) {
        if (arguments.length < 3) throw new TypeError("Failed to construct 'VTTCue': 3 arguments required, but only " + arguments.length + ' present.');
        super(startTime, endTime);
        this.text = String(text); this.region = null; this.vertical = ''; this.snapToLines = true; this.line = 'auto';
        this.lineAlign = 'start'; this.position = 'auto'; this.positionAlign = 'auto'; this.size = 100; this.align = 'center';
      }
      getCueAsHTML() { const f = document.createDocumentFragment(); f.appendChild(document.createTextNode(this.text)); return f; }
    }
    class TextTrack extends EventTarget {
      constructor() { throw new TypeError('Illegal constructor'); }
      get kind() { return trackSlots.get(this).kind; }
      get label() { return trackSlots.get(this).label; }
      get language() { return trackSlots.get(this).language; }
      get id() { return trackSlots.get(this).id; }
      get inBandMetadataTrackDispatchType() { return ''; }
      get mode() { return trackSlots.get(this).mode; }
      set mode(v) {
        const t = trackSlots.get(this);
        if (!['disabled', 'hidden', 'showing'].includes(v) || t.mode === v) return;
        t.mode = v;
        if (t.list) later(t.list, 'change');
      }
      get cues() { const t = trackSlots.get(this); return t.mode === 'disabled' ? null : t.cueList; }
      get activeCues() { const t = trackSlots.get(this); return t.mode === 'disabled' ? null : cueList([]); }
      addCue(cue) {
        if (!(cue instanceof TextTrackCue)) throw new TypeError("Failed to execute 'addCue' on 'TextTrack': parameter 1 is not of type 'TextTrackCue'.");
        const slot = cueSlots.get(cue);
        if (slot.track && slot.track !== this) slot.track.removeCue(cue);
        const items = trackSlots.get(this).cues;
        if (items.includes(cue)) return;
        slot.track = this;
        let at = items.length;
        while (at > 0 && (items[at - 1].startTime > cue.startTime || (items[at - 1].startTime === cue.startTime && items[at - 1].endTime < cue.endTime))) at--;
        items.splice(at, 0, cue);
      }
      removeCue(cue) {
        const items = trackSlots.get(this).cues, i = items.indexOf(cue);
        if (i < 0) throw domException("Failed to execute 'removeCue' on 'TextTrack': The specified cue is not listed in the TextTrack's list of cues.", 'NotFoundError');
        items.splice(i, 1);
        cueSlots.get(cue).track = null;
      }
    }
    for (const n of ['oncuechange']) Object.defineProperty(TextTrack.prototype, n, { get() { return trackSlots.get(this)[n] || null; }, set(f) {
      const t = trackSlots.get(this); if (t[n]) this.removeEventListener(n.slice(2), t[n]); t[n] = typeof f === 'function' ? f : null; if (t[n]) this.addEventListener(n.slice(2), t[n]); }, configurable: true, enumerable: true });
    class TextTrackList extends EventTarget {
      constructor() { throw new TypeError('Illegal constructor'); }
      get length() { return this._items.length; }
      getTrackById(id) { return this._items.find(t => t.id === String(id)) || null; }
      [Symbol.iterator]() { return this._items[Symbol.iterator](); }
    }
    for (const n of ['onaddtrack', 'onremovetrack', 'onchange']) Object.defineProperty(TextTrackList.prototype, n, { get() { return this['_' + n] || null; }, set(f) {
      if (this['_' + n]) this.removeEventListener(n.slice(2), this['_' + n]); this['_' + n] = typeof f === 'function' ? f : null; if (this['_' + n]) this.addEventListener(n.slice(2), this['_' + n]); }, configurable: true, enumerable: true });
    // A <track> element's TextTrack (its kind, label and language from its attributes;
    // disabled unless it's the default): made when first asked for, and in its media
    // element's textTracks (svelte.dev's video read track.cues and textTracks[0].mode:
    // undefined, the page's render threw and it showed its error page).
    const elementTracks = new WeakMap();
    const kinds = ['subtitles', 'captions', 'descriptions', 'chapters', 'metadata'];
    const elementTrack = (el) => {
      let t = elementTracks.get(el);
      if (t) return t;
      const k = (el.getAttribute('kind') || '').toLowerCase();
      t = newTrack(kinds.includes(k) ? k : el.hasAttribute('kind') ? 'metadata' : 'subtitles', el.getAttribute('label') || '', el.getAttribute('srclang') || '', null);
      const slot = trackSlots.get(t);
      slot.mode = el.hasAttribute('default') ? 'showing' : 'disabled';
      slot.id = el.id || '';
      elementTracks.set(el, t);
      const media = el.parentNode;
      if (media instanceof HTMLMediaElement) {
        const list = trackList(media);
        if (!list._items.includes(t)) { slot.list = list; list._items.push(t); }
      }
      return t;
    };
    const trackList = (el) => {
      const s = S(el);
      if (s.tracks) return s.tracks;
      const target = new EventTarget();
      Object.setPrototypeOf(target, TextTrackList.prototype);
      target._items = [];
      return s.tracks = new Proxy(target, {
        get(t, k) { if (typeof k === 'string' && /^(0|[1-9]\d*)$/.test(k)) return t._items[+k]; const v = Reflect.get(t, k, t); return typeof v === 'function' ? v.bind(t) : v; },
        set(t, k, v) { return Reflect.set(t, k, v, t); },
        has(t, k) { if (typeof k === 'string' && /^(0|[1-9]\d*)$/.test(k)) return +k < t._items.length; return Reflect.has(t, k); },
        getPrototypeOf() { return TextTrackList.prototype; },
      });
      // Its <track> children's, in order, first.
      if (typeof HTMLTrackElement === 'function')
        for (const c of Array.from(el.children)) if (c instanceof HTMLTrackElement) elementTrack(c);
      return s.tracks;
    };
    const newTrack = (kind, label, language, list) => {
      const t = new EventTarget();
      Object.setPrototypeOf(t, TextTrack.prototype);
      const items = [];
      trackSlots.set(t, { kind, label, language, id: '', mode: 'hidden', cues: items, cueList: cueList(items), list });
      return t;
    };
    def('textTracks', function () { return trackList(this); });
    if (typeof HTMLTrackElement === 'function') {
      const TP = HTMLTrackElement.prototype;
      const reflect = (name, attr = name) => { if (!Object.getOwnPropertyDescriptor(TP, name))
        Object.defineProperty(TP, name, { get() { return this.getAttribute(attr) || ''; }, set(v) { this.setAttribute(attr, String(v)); }, configurable: true, enumerable: true }); };
      reflect('src'); reflect('srclang'); reflect('label');
      if (!Object.getOwnPropertyDescriptor(TP, 'kind')) Object.defineProperty(TP, 'kind', { get() { return elementTrack(this).kind; }, set(v) { this.setAttribute('kind', String(v)); }, configurable: true, enumerable: true });
      if (!Object.getOwnPropertyDescriptor(TP, 'default')) Object.defineProperty(TP, 'default', { get() { return this.hasAttribute('default'); }, set(v) { v ? this.setAttribute('default', '') : this.removeAttribute('default'); }, configurable: true, enumerable: true });
      Object.defineProperty(TP, 'track', { get() { return elementTrack(this); }, configurable: true, enumerable: true });
      Object.defineProperty(TP, 'readyState', { get() { return 0; }, configurable: true, enumerable: true });   // (its cues aren't fetched)
      for (const [n, v] of [['NONE', 0], ['LOADING', 1], ['LOADED', 2], ['ERROR', 3]]) { Object.defineProperty(HTMLTrackElement, n, { value: v, enumerable: true }); Object.defineProperty(TP, n, { value: v, enumerable: true }); }
    }
    for (const [name, value] of [['TextTrack', TextTrack], ['TextTrackList', TextTrackList], ['TextTrackCue', TextTrackCue], ['VTTCue', VTTCue], ['TextTrackCueList', TextTrackCueList]])
      if (!global[name]) Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });

    // The camera for a page: navigator.mediaDevices. One for the page, whatever number of
    // streams it has asked for; let go of once none of their tracks is live. (No microphone
    // yet: nothing on a page could do anything with its sound.)
    const camera = global.__xwebCamera;
    delete global.__xwebCamera;
    const isStream = (v) => typeof global.MediaStream === 'function' && v instanceof global.MediaStream;
    if (global.isSecureContext && typeof navigator === 'object') {
      const key = {}, live = new Set();
      let size = null, asked = [];   // its pictures' size, while it's on; who's waiting for it
      const illegal = (k) => { if (k !== key) throw new TypeError('Illegal constructor'); };
      const on = (proto, names) => {
        for (const n of names) {
          const slot = Symbol('on' + n);
          Object.defineProperty(proto, 'on' + n, { get() { return this[slot] || null; }, set(f) {
            if (this[slot]) this.removeEventListener(n, this[slot]);
            this[slot] = typeof f === 'function' ? f : null;
            if (this[slot]) this.addEventListener(n, this[slot]);
          }, configurable: true, enumerable: true });
        }
      };
      const newId = () => typeof crypto === 'object' && crypto.randomUUID ? crypto.randomUUID() : String(Math.random()).slice(2);
      const kDevice = 'camera', kGroup = 'desktop', kName = 'Camera', kRate = 15;
      class OverconstrainedError extends DOMException {
        constructor(constraint, message = '') { super(message, 'OverconstrainedError'); this.constraint = String(constraint); }
      }
      class MediaStreamTrack extends EventTarget {
        constructor(k, wanted) {
          super();
          illegal(k);
          this._id = newId(); this._state = 'live'; this._wanted = wanted; this.enabled = true; this.contentHint = '';
          live.add(this);
        }
        get kind() { return 'video'; }
        get id() { return this._id; }
        get label() { return kName; }
        get muted() { return false; }
        get readyState() { return this._state; }
        stop() {
          if (this._state === 'ended') return;
          this._state = 'ended';
          live.delete(this);
          if (!live.size && size) { size = null; camera(false); }
        }
        clone() {
          const t = new MediaStreamTrack(key, this._wanted);
          t.enabled = this.enabled;
          if (this._state === 'ended') { t._state = 'ended'; live.delete(t); }
          return t;
        }
        getSettings() {
          const s = this._size;
          return { deviceId: kDevice, groupId: kGroup, width: s[0], height: s[1], aspectRatio: s[0] / s[1], frameRate: kRate, resizeMode: 'none' };
        }
        getCapabilities() { const s = this._size; return { deviceId: kDevice, groupId: kGroup, width: { min: s[0], max: s[0] }, height: { min: s[1], max: s[1] }, frameRate: { min: kRate, max: kRate }, facingMode: [] }; }
        getConstraints() { return Object.assign({}, this._wanted); }
        async applyConstraints(c) { if (this._state === 'live') { const no = impossible(c || {}); if (no) throw new OverconstrainedError(no); } this._wanted = c || {}; }
        get _size() { return size || this._was; }
      }
      on(MediaStreamTrack.prototype, ['ended', 'mute', 'unmute']);
      class MediaStream extends EventTarget {
        constructor(from) {
          super();
          this._id = newId();
          this._tracks = from === undefined ? [] : [...new Set(from instanceof MediaStream ? from._tracks : Array.from(from))];
          for (const t of this._tracks) if (!(t instanceof MediaStreamTrack)) throw new TypeError("Failed to construct 'MediaStream': not a MediaStreamTrack.");
        }
        get id() { return this._id; }
        get active() { return this._tracks.some(t => t.readyState === 'live'); }
        getTracks() { return this._tracks.slice(); }
        getVideoTracks() { return this._tracks.slice(); }
        getAudioTracks() { return []; }
        getTrackById(id) { return this._tracks.find(t => t.id === String(id)) || null; }
        addTrack(t) { if (!(t instanceof MediaStreamTrack)) throw new TypeError("Failed to execute 'addTrack' on 'MediaStream': parameter 1 is not of type 'MediaStreamTrack'."); if (!this._tracks.includes(t)) this._tracks.push(t); }
        removeTrack(t) { this._tracks = this._tracks.filter(x => x !== t); }
        clone() { return new MediaStream(this._tracks.map(t => t.clone())); }
      }
      on(MediaStream.prototype, ['addtrack', 'removetrack']);
      class MediaDeviceInfo {
        constructor(k, known) { illegal(k); this._known = known; }
        get kind() { return 'videoinput'; }
        get deviceId() { return this._known ? kDevice : ''; }
        get groupId() { return this._known ? kGroup : ''; }
        get label() { return this._known ? kName : ''; }
        toJSON() { return { deviceId: this.deviceId, kind: this.kind, label: this.label, groupId: this.groupId }; }
      }
      // What of `wanted` no camera here has ("exact", "min" and "max"; the rest are wishes).
      const impossible = (wanted) => {
        const has = { width: size ? size[0] : 640, height: size ? size[1] : 480, frameRate: kRate };
        for (const k of Object.keys(has)) {
          const c = wanted[k];
          if (c && typeof c === 'object' && ((c.exact !== undefined && +c.exact !== has[k]) || (c.min !== undefined && +c.min > has[k]) || (c.max !== undefined && +c.max < has[k]))) return k;
        }
        for (const [k, is] of [['deviceId', kDevice], ['groupId', kGroup], ['facingMode', null]]) {   // (which way it looks isn't known)
          const c = wanted[k];
          if (c && typeof c === 'object' && c.exact !== undefined && ![].concat(c.exact).includes(is)) return k;
        }
        return null;
      };
      const given = (wanted) => {
        const t = new MediaStreamTrack(key, wanted);
        t._was = size;
        return new MediaStream([t]);
      };
      let known = false;   // (a page hears what there is only once it has had one)
      class MediaDevices extends EventTarget {
        constructor(k) { super(); illegal(k); }
        async enumerateDevices() { return camera && known ? [new MediaDeviceInfo(key, true)] : [new MediaDeviceInfo(key, false)]; }
        getSupportedConstraints() { return { deviceId: true, groupId: true, facingMode: true, frameRate: true, width: true, height: true }; }
        async getUserMedia(c) {
          const video = c && c.video, audio = c && c.audio;
          if (!video && !audio) throw new TypeError("Failed to execute 'getUserMedia' on 'MediaDevices': At least one of audio and video must be requested");
          if (audio) throw domException('Requested device not found', 'NotFoundError');
          const wanted = typeof video === 'object' ? video : {}, no = impossible(wanted);
          if (no) throw new OverconstrainedError(no);
          if (size) return given(wanted);
          return new Promise((resolve, reject) => {
            asked.push([wanted, resolve, reject]);
            if (asked.length === 1 && !camera(true))
              for (const [, , reject] of asked.splice(0)) reject(domException('Permission denied', 'NotAllowedError'));
          });
        }
      }
      on(MediaDevices.prototype, ['devicechange']);
      Object.defineProperty(global, '__xwebCameraSays', { value: (what, w, h) => {
        if (what === 'on') {
          const all = asked.splice(0);
          if (!all.length) return camera(false);
          size = [w, h]; known = true;
          for (const [wanted, resolve] of all) resolve(given(wanted));
        } else if (what === 'ended') {   // (switched off, or another program has it)
          size = null;
          for (const t of [...live]) { t._state = 'ended'; live.delete(t); fire(t, 'ended'); }
        } else for (const [, , reject] of asked.splice(0))
          reject(domException({ NotAllowedError: 'Permission denied', NotFoundError: 'Requested device not found' }[what] || 'Could not start video source', what));
      } });
      const devices = new MediaDevices(key);
      Object.defineProperty(navigator, 'mediaDevices', { get() { return devices; }, configurable: true, enumerable: true });
      for (const [name, value] of [['MediaStream', MediaStream], ['MediaStreamTrack', MediaStreamTrack], ['MediaDevices', MediaDevices], ['MediaDeviceInfo', MediaDeviceInfo], ['OverconstrainedError', OverconstrainedError]])
        Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });
    }
    def('srcObject', function () { return S(this).srcObject || null; }, function (v) {
      const s = S(this), was = isStream(s.srcObject);
      s.srcObject = v;
      if (!was && !isStream(v)) return;
      s.error = null; s.started = false;
      if (isStream(v) && !v._tracks.length) v = null;   // (nothing in it to show)
      media(this, 'camera', isStream(v) ? 1 : 0);
      later(this, 'emptied');
      if (isStream(v)) later(this, 'loadstart');
    });
    P.play = function () {
      const el = this, s = S(el);
      return new Promise((resolve, reject) => {
        if (s.error) return reject(domException('Failed to load because no supported source was found.', 'NotSupportedError'));
        if (!el.currentSrc && !isStream(s.srcObject)) return reject(domException('The element has no supported sources.', 'NotSupportedError'));
        const was = s.paused;
        s.paused = false; s.started = true;
        media(el, 'muted', el.muted ? 1 : 0);   // (as the page has it now, before it plays)
        media(el, 'volume', s.volume);
        if (was) later(el, 'play');
        if (!media(el, 'play', s.rate)) {
          s.paused = true;
          return reject(domException("The element's media can't be played here.", 'NotSupportedError'));
        }
        if (info(el)[0]) { if (was) later(el, 'playing'); task(resolve); }
        else s.waiting.push([resolve, reject]);
      });
    };
    P.pause = function () {
      const s = S(this);
      if (!s.paused) {
        s.paused = true;
        media(this, 'pause', 0);
        later(this, 'timeupdate'); later(this, 'pause');
      }
      for (const [, reject] of s.waiting.splice(0)) reject(domException('The play() request was interrupted by a call to pause().', 'AbortError'));
    };
    P.load = function () {
      const s = S(this);
      s.error = null;
      if (!s.paused) { s.paused = true; later(this, 'pause'); }
      s.started = false;   // (its autoplaying flag set again: one with autoplay plays what's loaded now)
      for (const [, reject] of s.waiting.splice(0)) reject(domException('The play() request was interrupted by a new load request.', 'AbortError'));
      if (isStream(s.srcObject)) media(this, 'camera', 1);
      else media(this, 'load', 0);
      later(this, 'emptied'); later(this, 'loadstart');
    };
    P.fastSeek = function (t) { this.currentTime = t; };
    P.canPlayType = function (type) {
      const t = String(type).toLowerCase().trim();
      if (/mpegurl|dash\+xml/.test(t)) return '';   // streams: not yet
      if (!/^(video\/(mp4|webm|ogg|quicktime|x-m4v|mpeg)|audio\/(mp4|mpeg|mp3|webm|ogg|wav|x-wav|aac|flac|x-m4a))\b/.test(t)) return '';
      return /codecs=/.test(t) || /^audio\/(mpeg|mp3|aac|flac)\b/.test(t) ? 'probably' : 'maybe';   // (those hold one thing only)
    };
    P.addTextTrack = function (kind, label = '', language = '') {
      kind = String(kind);
      if (!['subtitles', 'captions', 'descriptions', 'chapters', 'metadata'].includes(kind))
        throw new TypeError("Failed to execute 'addTextTrack' on 'HTMLMediaElement': The provided value '" + kind + "' is not a valid enum value of type TextTrackKind.");
      const list = trackList(this), raw = list._items;
      const t = newTrack(kind, String(label), String(language), list);
      raw.push(t);
      const e = new Event('addtrack'); e.track = t;
      queueTask(() => list.dispatchEvent(e));
      return t;
    };
    if (typeof HTMLVideoElement === 'function') {
      const V = HTMLVideoElement.prototype;
      Object.defineProperty(V, 'videoWidth', { get() { return info(this)[4]; }, configurable: true, enumerable: true });
      Object.defineProperty(V, 'videoHeight', { get() { return info(this)[5]; }, configurable: true, enumerable: true });
      if (!('poster' in V)) Object.defineProperty(V, 'poster', { get() { const p = this.getAttribute('poster'); return p ? new URL(p, document.baseURI).href : ''; },
                                                               set(v) { this.setAttribute('poster', String(v)); }, configurable: true, enumerable: true });
      Object.defineProperty(V, 'playsInline', { get() { return this.hasAttribute('playsinline'); }, set(v) { if (v) this.setAttribute('playsinline', ''); else this.removeAttribute('playsinline'); }, configurable: true, enumerable: true });
      V.getVideoPlaybackQuality = function () { return { creationTime: performance.now(), droppedVideoFrames: 0, totalVideoFrames: 0, corruptedVideoFrames: 0 }; };
      V.requestVideoFrameCallback = function (cb) { return requestAnimationFrame(t => cb(t, { mediaTime: this.currentTime, presentedFrames: 0, width: this.videoWidth, height: this.videoHeight })); };
      V.cancelVideoFrameCallback = function (id) { cancelAnimationFrame(id); };
    }
    // Media Source Extensions: a MediaSource, its URL given to a <video>, and what's
    // appended to its SourceBuffers played (fragmented MP4; see media_source.h). The
    // bytes and their times are kept natively (__xwebMse); the rest is here.
    if (global.__xwebMse) {
      const mse = global.__xwebMse;
      delete global.__xwebMse;
      const key = {};
      const handlers = (proto, names) => {
        for (const n of names) {
          const slot = Symbol('on' + n);
          Object.defineProperty(proto, 'on' + n, {
            get() { return this[slot] || null; },
            set(f) {
              if (this[slot]) this.removeEventListener(n, this[slot]);
              this[slot] = typeof f === 'function' ? f : null;
              if (this[slot]) this.addEventListener(n, this[slot]);
            },
            configurable: true, enumerable: true });
        }
      };
      const timeRanges = (list) => Object.freeze({
        length: list.length / 2,
        start(i) { if (!(i >= 0 && i < list.length / 2)) throw domException('Index out of range', 'IndexSizeError'); return list[2 * i]; },
        end(i) { if (!(i >= 0 && i < list.length / 2)) throw domException('Index out of range', 'IndexSizeError'); return list[2 * i + 1]; } });
      // Where all of a MediaSource's buffers have something (what the element has).
      const together = (buffers) => {
        let out = null;
        for (const b of buffers) {
          const r = mse('buffered', b._id);
          if (!out) { out = r; continue; }
          const both = [];
          for (let i = 0; i < out.length; i += 2)
            for (let j = 0; j < r.length; j += 2) {
              const s = Math.max(out[i], r[j]), e = Math.min(out[i + 1], r[j + 1]);
              if (e > s) both.push(s, e);
            }
          out = both;
        }
        return out || [];
      };
      class SourceBufferList extends EventTarget {
        constructor(k) { super(); if (k !== key) throw new TypeError('Illegal constructor'); this._list = []; }
        get length() { return this._list.length; }
        _add(b) { Object.defineProperty(this, this._list.length, { value: b, configurable: true, enumerable: true }); this._list.push(b); }
        _remove(b) {
          const i = this._list.indexOf(b);
          if (i < 0) return false;
          for (let j = 0; j < this._list.length; j++) delete this[j];
          this._list.splice(i, 1);
          this._list.forEach((x, j) => Object.defineProperty(this, j, { value: x, configurable: true, enumerable: true }));
          return true;
        }
        [Symbol.iterator]() { return this._list[Symbol.iterator](); }
      }
      handlers(SourceBufferList.prototype, ['addsourcebuffer', 'removesourcebuffer']);
      class SourceBuffer extends EventTarget {
        constructor(k, source, id, type) {
          super();
          if (k !== key) throw new TypeError('Illegal constructor');
          this._source = source; this._id = id; this._type = type; this._updating = false; this._work = 0;
          this._mode = 'segments'; this._offset = 0; this.appendWindowStart = 0; this.appendWindowEnd = Infinity;
          this.audioTracks = []; this.videoTracks = []; this.textTracks = [];
        }
        get updating() { return this._updating; }
        get mode() { return this._mode; }
        set mode(v) {
          v = String(v);
          if (v !== 'segments' && v !== 'sequence') return;
          this._usable();
          this._mode = v;
        }
        get timestampOffset() { return this._offset; }
        set timestampOffset(v) {
          this._usable();
          this._offset = Number(v) || 0;
        }
        get buffered() {
          if (!this._source) throw domException('This SourceBuffer has been removed from the parent media source.', 'InvalidStateError');
          return timeRanges(mse('buffered', this._id));
        }
        _usable() {
          if (!this._source) throw domException('This SourceBuffer has been removed from the parent media source.', 'InvalidStateError');
          if (this._updating) throw domException('This SourceBuffer is still processing an appendBuffer or remove operation.', 'InvalidStateError');
        }
        appendBuffer(data) {
          this._usable();
          let bytes;
          if (data instanceof ArrayBuffer) bytes = new Uint8Array(data.slice(0));
          else if (ArrayBuffer.isView(data)) bytes = new Uint8Array(data.buffer, data.byteOffset, data.byteLength).slice();
          else throw new TypeError("Failed to execute 'appendBuffer' on 'SourceBuffer': The provided value is not of type '(ArrayBuffer or ArrayBufferView)'.");
          const source = this._source;
          if (source._readyState === 'ended') { source._readyState = 'open'; later(source, 'sourceopen'); }
          this._updating = true;
          const work = ++this._work;
          task(() => {
            if (work !== this._work) return;   // (aborted)
            fire(this, 'updatestart');
            const ok = mse('append', this._id, bytes, this._offset, this._mode === 'sequence');
            if (this._mode === 'sequence') this._offset = mse('offset', this._id);
            this._updating = false;
            const locked = ok && mse('protection', this._id);
            if (locked && source._el) S.protectedBy(source._el, locked[0], locked[1]);
            if (!ok) {
              fire(this, 'error');
              fire(this, 'updateend');
              if (source._readyState === 'open') source.endOfStream('decode');
              return;
            }
            fire(this, 'update');
            fire(this, 'updateend');
            source._appended();
          });
        }
        abort() {
          if (!this._source) throw domException('This SourceBuffer has been removed from the parent media source.', 'InvalidStateError');
          if (this._source._readyState !== 'open') throw domException("The parent media source's readyState is not 'open'.", 'InvalidStateError');
          if (this._updating) { this._updating = false; ++this._work; fire(this, 'abort'); fire(this, 'updateend'); }
        }
        remove(start, end) {
          this._usable();
          start = Number(start); end = Number(end);
          if (!(start >= 0) || !(end > start)) throw new TypeError('The start and end of what to remove are out of range.');
          this._updating = true;
          const work = ++this._work;
          task(() => {
            if (work !== this._work) return;
            fire(this, 'updatestart');
            mse('remove', this._id, start, end);
            this._updating = false;
            fire(this, 'update');
            fire(this, 'updateend');
          });
        }
        changeType(type) {
          this._usable();
          if (!MediaSource.isTypeSupported(type)) throw domException("The type provided ('" + type + "') is unsupported.", 'NotSupportedError');
          this._type = String(type);
        }
      }
      handlers(SourceBuffer.prototype, ['updatestart', 'update', 'updateend', 'error', 'abort']);
      class MediaSource extends EventTarget {
        constructor() {
          super();
          this._id = mse('create'); this._readyState = 'closed'; this._duration = NaN; this._el = null;
          this._buffers = new SourceBufferList(key); this._active = new SourceBufferList(key);
        }
        static isTypeSupported(type) { return !!mse('supports', String(type)); }
        static get canConstructInDedicatedWorker() { return false; }
        get readyState() { return this._readyState; }
        get sourceBuffers() { return this._buffers; }
        get activeSourceBuffers() { return this._active; }
        get duration() { return this._readyState === 'closed' ? NaN : this._duration; }
        set duration(v) {
          v = Number(v);
          if (isNaN(v) || v < 0) throw new TypeError('The duration provided is negative or not a number.');
          if (this._readyState !== 'open') throw domException("The MediaSource's readyState is not 'open'.", 'InvalidStateError');
          if (this._buffers._list.some(b => b._updating)) throw domException('A SourceBuffer is still updating.', 'InvalidStateError');
          const was = this._duration;
          this._duration = v;
          if (was !== v && this._el) later(this._el, 'durationchange');
        }
        addSourceBuffer(type) {
          type = String(type);
          if (!type) throw new TypeError('The type provided is empty.');
          if (!MediaSource.isTypeSupported(type)) throw domException("The type provided ('" + type + "') is unsupported.", 'NotSupportedError');
          if (this._readyState !== 'open') throw domException("The MediaSource's readyState is not 'open'.", 'InvalidStateError');
          const b = new SourceBuffer(key, this, mse('add', this._id, type), type);
          this._buffers._add(b); this._active._add(b);
          later(this._buffers, 'addsourcebuffer'); later(this._active, 'addsourcebuffer');
          return b;
        }
        removeSourceBuffer(b) {
          if (!(b instanceof SourceBuffer) || !this._buffers._list.includes(b)) throw domException('The SourceBuffer provided is not found in this MediaSource.', 'NotFoundError');
          if (b._updating) { b._updating = false; ++b._work; fire(b, 'abort'); fire(b, 'updateend'); }
          this._buffers._remove(b);
          if (this._active._remove(b)) later(this._active, 'removesourcebuffer');
          later(this._buffers, 'removesourcebuffer');
          mse('drop', this._id, b._id);
          b._source = null;
        }
        endOfStream(error) {
          if (this._readyState !== 'open') throw domException("The MediaSource's readyState is not 'open'.", 'InvalidStateError');
          if (this._buffers._list.some(b => b._updating)) throw domException('A SourceBuffer is still updating.', 'InvalidStateError');
          this._readyState = 'ended';
          later(this, 'sourceended');
          if (error) { if (this._el) S(this._el).error = { code: error === 'network' ? 2 : 3, message: '' }; return; }
          let end = 0;
          for (const b of this._buffers._list) { const r = mse('buffered', b._id); if (r.length) end = Math.max(end, r[r.length - 1]); }
          if (end > 0 && this._duration !== end) { this._duration = end; if (this._el) later(this._el, 'durationchange'); }
          mse('end', this._id);
        }
        setLiveSeekableRange() {}
        clearLiveSeekableRange() {}
        // (Attached again, under a new URL, while open: closed first, as being detached
        // does, its SourceBuffers gone. dash.js does so between periods; a player kept
        // reading the old ones, which nothing more was appended to.)
        _attach(el) {
          if (this._readyState !== 'closed') this._detach();
          this._el = el; this._readyState = 'open'; mse('bind', this._id, el); fire(this, 'sourceopen');
        }
        _detach() {
          if (this._readyState === 'closed') return;
          if (this._el) mse('unbind', this._id, this._el);
          this._readyState = 'closed'; this._el = null; this._duration = NaN;
          for (const b of this._buffers._list.slice()) { this._buffers._remove(b); this._active._remove(b); mse('drop', this._id, b._id); b._source = null; }
          later(this, 'sourceclose');
        }
        // What's been appended: the element's loading, as it goes.
        _appended() {
          const el = this._el;
          if (!el) return;
          const s = S(el);
          // Playing, and not loaded yet (play() came before there was a SourceBuffer to
          // read): asked for again.
          if (!s.paused && !info(el)[0]) media(el, 'play', s.rate);
          // (Its first initialization segment: a duration, as browsers give one that says
          // none, of Infinity until the page sets it.)
          if (!s.mseMeta) {
            s.mseMeta = true;
            if (isNaN(this._duration)) this._duration = Infinity;
            later(el, 'durationchange');
            later(el, 'loadedmetadata');
          }
          if (!s.mseData && mediaReady(el, this) === 4) {
            s.mseData = true;
            later(el, 'loadeddata'); later(el, 'canplay'); later(el, 'canplaythrough');
            if (el.autoplay && s.paused && !s.started) task(() => { if (S(el).paused && !S(el).started) el.play().catch(() => {}); });
          }
        }
      }
      handlers(MediaSource.prototype, ['sourceopen', 'sourceended', 'sourceclose']);
      const mediaReady = (el, ms) => {
        if (!S(el).mseMeta) return 0;
        const r = together(ms._active._list), t = el.currentTime;
        for (let i = 0; i < r.length; i += 2) if (t >= r[i] - 0.1 && t < r[i + 1]) return 4;
        return 1;
      };
      // blob: URLs for a MediaSource too; a <video> given one is attached to it.
      const sources = new Map();
      const blobUrl = URL.createObjectURL, revokeUrl = URL.revokeObjectURL;
      URL.createObjectURL = function createObjectURL(obj) {
        if (!(obj instanceof MediaSource)) return blobUrl(obj);
        let id = '';
        for (let i = 0; i < 32; i++) id += '0123456789abcdef'[Math.floor(Math.random() * 16)];
        const url = 'blob:' + (typeof location === 'object' && location.origin ? location.origin : 'null') + '/' +
          id.slice(0, 8) + '-' + id.slice(8, 12) + '-' + id.slice(12, 16) + '-' + id.slice(16, 20) + '-' + id.slice(20);
        if (sources.size < 1000) sources.set(url, obj);
        mse('url', obj._id, url);
        return url;
      };
      URL.revokeObjectURL = function revokeObjectURL(url) {
        url = String(url);
        if (sources.delete(url)) mse('revoke', url);
        else revokeUrl(url);
      };
      const attach = (el) => {
        const s = S(el), url = el.getAttribute('src');
        // (Another source, or loaded again: the last one's error is gone with it.)
        if (url !== s.attachedSrc) { s.error = null; s.attachedSrc = url; }
        const ms = url ? sources.get(url) || null : null;
        if (s.ms && s.ms !== ms) { s.ms._detach(); s.ms = null; s.mseMeta = s.mseData = false; }
        if (ms && !s.ms && ms._readyState === 'closed') {
          s.ms = ms;
          task(() => { if (S(el).ms === ms && ms._readyState === 'closed') ms._attach(el); });
        }
      };
      let srcAt = P;
      while (srcAt && !Object.getOwnPropertyDescriptor(srcAt, 'src')) srcAt = Object.getPrototypeOf(srcAt);
      const srcDesc = srcAt && Object.getOwnPropertyDescriptor(srcAt, 'src');
      if (srcDesc && srcDesc.set)
        Object.defineProperty(P, 'src', { get() { return srcDesc.get.call(this); }, set(v) { srcDesc.set.call(this, v); attach(this); }, configurable: true, enumerable: true });
      const setAttr = Element.prototype.setAttribute, removeAttr = Element.prototype.removeAttribute;
      P.setAttribute = function setAttribute(name, value) { setAttr.call(this, name, value); if (String(name).toLowerCase() === 'src') attach(this); };
      P.removeAttribute = function removeAttribute(name) { removeAttr.call(this, name); if (String(name).toLowerCase() === 'src') attach(this); };
      const load = P.load;
      P.load = function () { const s = S(this); if (s.ms) { s.ms._detach(); s.ms = null; s.mseMeta = s.mseData = false; } load.call(this); attach(this); };
      // What the element says, from its MediaSource while it has one.
      const fromSource = (name, f) => {
        const d = Object.getOwnPropertyDescriptor(P, name);
        Object.defineProperty(P, name, { get() { const ms = S(this).ms; return ms ? f(this, ms) : d.get.call(this); }, set: d.set, configurable: true, enumerable: true });
      };
      fromSource('duration', (el, ms) => ms.duration);
      fromSource('buffered', (el, ms) => timeRanges(together(ms._active._list)));
      fromSource('seekable', (el, ms) => {
        if (ms.duration >= 0 && isFinite(ms.duration)) return timeRanges([0, ms.duration]);
        const r = together(ms._active._list);
        return timeRanges(r.length ? [r[0], r[r.length - 1]] : []);
      });
      fromSource('readyState', (el, ms) => mediaReady(el, ms));
      Object.defineProperty(global, 'MediaSource', { value: MediaSource, writable: true, configurable: true, enumerable: false });
      for (const [name, value] of [['SourceBuffer', SourceBuffer], ['SourceBufferList', SourceBufferList]])
        Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });

      // Encrypted Media Extensions, with the one key system there is without anyone's secret:
      // Clear Key (org.w3.clearkey), whose keys the page itself has. Any other is refused, as
      // a browser without it does. What's protected is ISO Common Encryption's 'cenc'.
      const kidText = (bytes) => btoa(String.fromCharCode(...bytes)).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
      const kidBytes = (text) => {
        if (typeof text !== 'string' || /[^A-Za-z0-9_-]/.test(text)) return null;   // (base64url, unpadded)
        try { return Uint8Array.from(atob(text.replace(/-/g, '+').replace(/_/g, '/') + '==='.slice((text.length + 3) % 4)), c => c.charCodeAt(0)); } catch (e) { return null; }
      };
      const bytesOf = (data, what) => {
        if (data instanceof ArrayBuffer) return new Uint8Array(data.slice(0));
        if (ArrayBuffer.isView(data)) return new Uint8Array(data.buffer, data.byteOffset, data.byteLength).slice();
        throw new TypeError(what + " is not of type '(ArrayBuffer or ArrayBufferView)'.");
      };
      class MediaEncryptedEvent extends Event {
        constructor(type, init = {}) { super(type, init); this._t = String(init.initDataType || ''); this._d = init.initData || null; }
        get initDataType() { return this._t; }
        get initData() { return this._d; }
      }
      class MediaKeyMessageEvent extends Event {
        constructor(type, init) {
          super(type, init);
          if (!init || !init.messageType || !(init.message instanceof ArrayBuffer)) throw new TypeError("Failed to construct 'MediaKeyMessageEvent': messageType and message are required.");
          this._t = String(init.messageType); this._m = init.message;
        }
        get messageType() { return this._t; }
        get message() { return this._m; }
      }
      // The key IDs the initialization data names. (The Common PSSH box, version 1, lists
      // them; the boxes of other key systems are theirs.)
      const kCommonPssh = '1077efecc0b24d02ace33c1e52e2fb4b';
      const idsIn = (type, data) => {
        const ids = [];
        if (type === 'keyids') {
          let said;
          try { said = JSON.parse(new TextDecoder().decode(data)); } catch (e) { throw new TypeError('The initialization data is not JSON.'); }
          if (!said || !Array.isArray(said.kids) || !said.kids.length) throw new TypeError('The initialization data has no "kids".');
          for (const k of said.kids) {
            const id = kidBytes(k);
            if (!id || !id.length || id.length > 512) throw new TypeError('A key ID is not base64url.');
            ids.push(id);
          }
          return ids;
        }
        const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
        for (let at = 0; at < data.length;) {
          if (at + 32 > data.length) throw new TypeError('The initialization data is not PSSH boxes.');
          const size = view.getUint32(at), end = at + size;
          if (size < 32 || end > data.length || view.getUint32(at + 4) !== 0x70737368) throw new TypeError('The initialization data is not PSSH boxes.');
          const system = Array.from(data.subarray(at + 12, at + 28), b => b.toString(16).padStart(2, '0')).join('');
          if (data[at + 8] > 0 && system === kCommonPssh) {
            const n = view.getUint32(at + 28);
            if (n > (size - 32) / 16) throw new TypeError('The initialization data is not PSSH boxes.');
            for (let i = 0; i < n; i++) ids.push(data.slice(at + 32 + 16 * i, at + 48 + 16 * i));
          }
          at = end;
        }
        return ids;
      };
      class MediaKeyStatusMap {
        constructor(k) { if (k !== key) throw new TypeError('Illegal constructor'); this._keys = []; }
        get size() { return this._keys.length; }
        _of(id) { const text = kidText(bytesOf(id, 'The key ID')); return this._keys.find(e => e.text === text); }
        has(id) { return !!this._of(id); }
        get(id) { const e = this._of(id); return e ? e.status : undefined; }
        *entries() { for (const e of this._keys.slice()) yield [e.id.slice().buffer, e.status]; }
        *keys() { for (const [id] of this.entries()) yield id; }
        *values() { for (const [, status] of this.entries()) yield status; }
        forEach(f, self) { for (const [id, status] of this.entries()) f.call(self, status, id, this); }
        [Symbol.iterator]() { return this.entries(); }
      }
      class MediaKeySession extends EventTarget {
        constructor(k, keys) {
          super();
          if (k !== key) throw new TypeError('Illegal constructor');
          this._of = keys; this._id = ''; this._asked = false; this._ready = false; this._over = false;
          this._statuses = new MediaKeyStatusMap(key);
          this._closed = new Promise(resolve => { this._sayClosed = resolve; });
        }
        get sessionId() { return this._id; }
        get expiration() { return NaN; }
        get closed() { return this._closed; }
        get keyStatuses() { return this._statuses; }
        async generateRequest(type, data) {
          if (this._over || this._asked) throw domException(this._over ? 'The session is closed.' : 'The session has been used already.', 'InvalidStateError');
          type = String(type);
          data = bytesOf(data, 'The initialization data');
          this._asked = true;
          if (!type) throw new TypeError('The initialization data type is empty.');
          if (!data.length) throw new TypeError('The initialization data is empty.');
          if (type !== 'cenc' && type !== 'keyids') throw domException("The initialization data type '" + type + "' is not supported.", 'NotSupportedError');
          const ids = idsIn(type, data);
          if (!ids.length) throw domException('The initialization data names no key.', 'NotSupportedError');
          await undefined;
          if (this._over) throw domException('The session is closed.', 'InvalidStateError');
          let id = '';
          for (let i = 0; i < 32; i++) id += '0123456789ABCDEF'[Math.floor(Math.random() * 16)];
          this._id = id; this._ready = true;
          const message = new TextEncoder().encode(JSON.stringify({ kids: ids.map(kidText), type: 'temporary' })).buffer;
          task(() => { if (!this._over) this.dispatchEvent(new MediaKeyMessageEvent('message', { messageType: 'license-request', message })); });
        }
        async load(id) {
          if (!String(id)) throw new TypeError('The session ID is empty.');
          throw new TypeError('A temporary session has nothing kept to load.');
        }
        async update(response) {
          if (this._over || !this._ready) throw domException(this._over ? 'The session is closed.' : 'The session has asked for nothing yet.', 'InvalidStateError');
          response = bytesOf(response, 'The response');
          if (!response.length) throw new TypeError('The response is empty.');
          let set;
          try { set = JSON.parse(new TextDecoder().decode(response)); } catch (e) { throw new TypeError('The response is not a JSON Web Key Set.'); }
          if (!set || !Array.isArray(set.keys) || (set.type !== undefined && set.type !== 'temporary')) throw new TypeError('The response is not a JSON Web Key Set.');
          const got = [];
          for (const k of set.keys) {
            if (!k || k.kty !== 'oct') throw new TypeError("A key in the response is not of type 'oct'.");
            const id = kidBytes(k.kid), value = kidBytes(k.k);
            if (!id || !id.length || id.length > 512 || !value || value.length !== 16) throw new TypeError('A key in the response is not 16 bytes with an ID, both base64url.');
            got.push({ id, text: kidText(id), value, status: 'usable' });
          }
          if (!got.length) throw new TypeError('The response has no keys.');
          await undefined;
          if (this._over) throw domException('The session is closed.', 'InvalidStateError');
          const all = this._statuses._keys;
          for (const e of got) {
            const at = all.findIndex(x => x.text === e.text);
            if (at < 0) all.push(e); else all[at] = e;
          }
          this._changed();
        }
        async close() {
          if (this._over) return;
          if (!this._ready) throw domException('The session has asked for nothing yet.', 'InvalidStateError');
          this._over = true;
          this._statuses._keys = [];
          this._of._sessions.delete(this);
          this._changed();
          this._sayClosed('closed-by-application');
        }
        async remove() {
          if (this._over || !this._ready) throw domException(this._over ? 'The session is closed.' : 'The session has asked for nothing yet.', 'InvalidStateError');
          for (const e of this._statuses._keys) e.status = 'released';
          this._changed();
        }
        _changed() {
          later(this, 'keystatuseschange');
          this._of._changed();
        }
      }
      handlers(MediaKeySession.prototype, ['message', 'keystatuseschange']);
      class MediaKeys {
        constructor(k) { if (k !== key) throw new TypeError('Illegal constructor'); this._sessions = new Set(); this._el = null; }
        createSession(type = 'temporary') {
          type = String(type);
          if (type !== 'temporary' && type !== 'persistent-license')
            throw new TypeError("Failed to execute 'createSession' on 'MediaKeys': The provided value '" + type + "' is not a valid enum value of type MediaKeySessionType.");
          if (type !== 'temporary') throw domException('The session type is not supported.', 'NotSupportedError');
          const s = new MediaKeySession(key, this);
          this._sessions.add(s);
          return s;
        }
        async setServerCertificate(certificate) {
          if (!bytesOf(certificate, 'The certificate').length) throw new TypeError('The certificate is empty.');
          return false;   // (there's no server to be sure of)
        }
        // The keys of all its sessions, told to the element it's on.
        _changed() {
          if (!this._el) return;
          const usable = [];
          for (const s of this._sessions) for (const e of s._statuses._keys) if (e.status === 'usable' && e.id.length === 16) usable.push(e);
          const bytes = new Uint8Array(32 * usable.length);
          usable.forEach((e, i) => { bytes.set(e.id, 32 * i); bytes.set(e.value, 32 * i + 16); });
          mse('keys', 0, this._el, bytes);
          media(this._el, 'keys', usable.length);
        }
      }
      class MediaKeySystemAccess {
        constructor(k, config) { if (k !== key) throw new TypeError('Illegal constructor'); this._config = config; }
        get keySystem() { return 'org.w3.clearkey'; }
        getConfiguration() { return JSON.parse(JSON.stringify(this._config)); }
        async createMediaKeys() { return new MediaKeys(key); }
      }
      // What of a configuration can be had: null, if something it needs can't.
      const configured = (c) => {
        const list = (v) => v === undefined ? [] : Array.from(v);
        const types = list(c.initDataTypes).map(String), can = types.filter(t => t === 'cenc' || t === 'keyids');
        if (types.length && !can.length) return null;
        if (c.distinctiveIdentifier === 'required' || c.persistentState === 'required') return null;
        const sessions = c.sessionTypes === undefined ? ['temporary'] : list(c.sessionTypes).map(String);
        if (sessions.some(t => t !== 'temporary')) return null;
        const capable = (all, kind) => list(all).filter(x => {
          const type = String(x.contentType || '');
          return type.toLowerCase().startsWith(kind + '/mp4') && /codecs\s*=/i.test(type) && MediaSource.isTypeSupported(type) && !x.robustness &&
            (x.encryptionScheme === undefined || x.encryptionScheme === null || x.encryptionScheme === 'cenc');
        }).map(x => ({ contentType: String(x.contentType), encryptionScheme: x.encryptionScheme || null, robustness: '' }));
        const video = capable(c.videoCapabilities, 'video'), audio = capable(c.audioCapabilities, 'audio');
        if ((list(c.videoCapabilities).length && !video.length) || (list(c.audioCapabilities).length && !audio.length) || (!video.length && !audio.length)) return null;
        return { label: c.label === undefined ? '' : String(c.label), initDataTypes: can, audioCapabilities: audio, videoCapabilities: video,
                 distinctiveIdentifier: 'not-allowed', persistentState: 'not-allowed', sessionTypes: sessions };
      };
      if (global.isSecureContext && typeof navigator === 'object') {
        const ask = { async requestMediaKeySystemAccess(system, configurations) {
          if (arguments.length < 2) throw new TypeError("Failed to execute 'requestMediaKeySystemAccess' on 'Navigator': 2 arguments required.");
          system = String(system);
          const all = Array.from(configurations);
          if (!system) throw new TypeError('The keySystem parameter is empty.');
          if (!all.length) throw new TypeError('The supportedConfigurations parameter is empty.');
          if (system === 'org.w3.clearkey')
            for (const c of all) {
              const config = configured(Object(c));
              if (config) return new MediaKeySystemAccess(key, config);
            }
          throw domException('Unsupported keySystem or supportedConfigurations.', 'NotSupportedError');
        } };
        Object.defineProperty(navigator, 'requestMediaKeySystemAccess', { value: ask.requestMediaKeySystemAccess, writable: true, configurable: true, enumerable: true });
        def('mediaKeys', function () { return S(this).keys || null; });
        P.setMediaKeys = async function setMediaKeys(keys) {
          if (keys !== null && !(keys instanceof MediaKeys)) throw new TypeError("Failed to execute 'setMediaKeys' on 'HTMLMediaElement': parameter 1 is not of type 'MediaKeys'.");
          const s = S(this);
          if (s.keys === keys || (!s.keys && !keys)) return;
          if (keys && keys._el) throw domException('The MediaKeys object is already in use by another media element.', 'QuotaExceededError');
          if (s.keys) { s.keys._el = null; mse('keys', 0, this, new Uint8Array(0)); }
          s.keys = keys;
          if (keys) { keys._el = this; keys._changed(); }
        };
        handlers(P, ['encrypted', 'waitingforkey']);
        for (const [name, value] of [['MediaKeys', MediaKeys], ['MediaKeySession', MediaKeySession], ['MediaKeyStatusMap', MediaKeyStatusMap], ['MediaKeySystemAccess', MediaKeySystemAccess],
                                     ['MediaKeyMessageEvent', MediaKeyMessageEvent], ['MediaEncryptedEvent', MediaEncryptedEvent]])
          Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });
      }
      // Protected media came: the page is told, with its PSSH boxes; without any, with the
      // key IDs it's locked with, as "keyids" (either is what generateRequest() takes).
      const protectedBy = (el, pssh, ids) => {
        if (!global.isSecureContext) return;
        let type = 'cenc', data = pssh;
        if (!pssh || !pssh.byteLength) {
          const all = new Uint8Array(ids), kids = [];
          for (let i = 0; i + 16 <= all.length; i += 16) kids.push(kidText(all.subarray(i, i + 16)));
          if (!kids.length) return;
          type = 'keyids'; data = new TextEncoder().encode(JSON.stringify({ kids })).buffer;
        }
        task(() => el.dispatchEvent(new MediaEncryptedEvent('encrypted', { initDataType: type, initData: data })));
      };
      S.protectedBy = protectedBy;
    }
    Object.defineProperty(global, '__xwebMediaEvent', { value: (el, type) => {
      const s = S(el);
      switch (type) {
        case 'autoplay':
          if (el.autoplay && s.paused && !s.started) el.play().catch(() => {});
          return;
        case 'error':
          s.error = { code: 4, message: 'MEDIA_ERR_SRC_NOT_SUPPORTED', MEDIA_ERR_SRC_NOT_SUPPORTED: 4 };
          for (const [, reject] of s.waiting.splice(0)) reject(domException('Failed to load because no supported source was found.', 'NotSupportedError'));
          fire(el, 'error');
          return;
        case 'playing':
          if (s.paused) return;
          fire(el, 'playing');
          for (const [resolve] of s.waiting.splice(0)) resolve();
          return;
        case 'ended':
          fire(el, 'timeupdate');
          if (!el.loop && !s.paused) { s.paused = true; fire(el, 'pause'); }
          fire(el, 'ended');
          return;
        default:
          // (A protected file's key IDs, in hex: "encrypted:a1a2...".)
          if (type.startsWith('encrypted:')) {
            if (S.protectedBy) S.protectedBy(el, null, Uint8Array.from(type.slice(10).match(/../g) || [], h => parseInt(h, 16)));
            return;
          }
          fire(el, type);
      }
    } });
  }
  if (typeof HTMLAudioElement === 'function' && !global.Audio) {
    global.Audio = function Audio(src) {
      if (!new.target) throw new TypeError("Constructor Audio requires 'new'");
      const a = document.createElement('audio');
      a.setAttribute('preload', 'auto');
      if (src !== undefined) a.setAttribute('src', String(src));
      return a;
    };
    global.Audio.prototype = HTMLAudioElement.prototype;
  }

  // MessageChannel: two ports; what one posts arrives at the other as a task (a
  // "message" event), once it has started (onmessage starts it).
  class MessagePort extends EventTarget {
    constructor(key) {
      super();
      if (key !== portKey) throw new TypeError('Illegal constructor');
      this._other = null; this._started = false; this._closed = false; this._queue = []; this._pending = 0; this._onmessage = null; this.onmessageerror = null;
    }
    get onmessage() { return this._onmessage; }
    set onmessage(f) { this._onmessage = typeof f === 'function' ? f : null; this.start(); }
    postMessage(data, transfer) {
      const ports = portsOf(transfer);
      if (ports.includes(this)) throw domException('A port could not be sent through itself.', 'DataCloneError');
      const id = portIds.get(this), to = this._other;
      if (id) { portPost(id, wire.encode(data, ports), ports.map(sendPort)); return; }
      if (this._closed || !to || to._closed) return;
      const now = ports.map(movePort);
      to._take(cloneWith(data, ports, now), now);
    }
    start() { if (this._started) return; this._started = true; this._flush(); }
    close() {
      const id = portIds.get(this);
      if (id) { portIds.delete(this); portsById.delete(id); portClose(id); }
      this._closed = true; this._queue.length = 0;
    }
    _take(data, ports) { this._queue.push({ data, ports }); if (this._started) this._flush(); }
    // Each message its own task. (One task for the queue and whatever its handlers
    // posted meanwhile never ended for a scheduler that yields by posting a message,
    // React's: 11st.co.kr's page held the window for 32 seconds.)
    _flush() {
      for (let n = this._queue.length - this._pending; n > 0; --n) {
        this._pending++;
        queueTask(() => {
          this._pending--;
          if (!this._queue.length || this._closed) return;
          const { data, ports } = this._queue.shift();
          const e = new MessageEvent('message', { data, origin: '', ports });
          this.dispatchEvent(e);
          if (this._onmessage) try { this._onmessage.call(this, e); } catch (x) { reportError(x); }
        });
      }
    }
  }
  const portKey = {};
  // A port sent in a message: here, another port in its place (movePort); to another
  // engine (a frame's), one end of a pair the browser carries messages between, its id
  // (sendPort). A port whose other end went is known by the id of the end it has.
  const portIds = new WeakMap(), portsById = new Map(), sentPorts = new WeakSet();
  const portPair = global.__xwebPortPair, portPost = global.__xwebPortPost, portKeep = global.__xwebPortKeep, portClose = global.__xwebPortClose;
  for (const k of ['__xwebPortPair', '__xwebPortPost', '__xwebPortKeep', '__xwebPortClose']) delete global[k];
  const bindPort = (p, id) => { portIds.set(p, id); portsById.set(id, p); return p; };
  const takePort = (id) => bindPort(new MessagePort(portKey), id);
  // The ports in a transfer list (or an options object's).
  // (Filled in with the canvases, below.)
  const offscreen = { is: () => false, isBitmap: () => false };
  const portsOf = (transfer) => {
    const list = Array.isArray(transfer) ? transfer : transfer && typeof transfer === 'object' && Array.isArray(transfer.transfer) ? transfer.transfer : [];
    const ports = list.filter((p) => p instanceof MessagePort);
    if (new Set(ports).size !== ports.length || ports.some((p) => sentPorts.has(p))) throw domException('A port could not be sent twice.', 'DataCloneError');
    const canvases = list.filter((v) => offscreen.is(v)), bitmaps = list.filter((v) => offscreen.isBitmap(v));
    if (canvases.length) ports.canvases = canvases;
    if (bitmaps.length) ports.bitmaps = bitmaps;
    return ports;
  };
  const leavePort = (p) => { sentPorts.add(p); p._closed = true; p._other = null; p._queue = []; };
  const movePort = (p) => {
    const q = new MessagePort(portKey), id = portIds.get(p);
    q._queue = p._queue; q._closed = p._closed; q._other = p._other;
    if (q._other) q._other._other = q;
    if (id) { portIds.delete(p); bindPort(q, id); }
    leavePort(p);
    return q;
  };
  const sendPort = (p) => {
    const queue = p._queue, other = p._other;
    let id = portIds.get(p);
    if (id) {
      portIds.delete(p);
      portsById.delete(id);
    } else {
      const pair = portPair();
      id = pair[0];
      if (other && !other._closed && !p._closed) { other._other = null; bindPort(other, pair[1]); }
      else portClose(pair[1]);
    }
    for (const m of queue) portKeep(id, wire.encode(m.data, m.ports), m.ports.map(sendPort));
    leavePort(p);
    return id;
  };
  Object.defineProperty(global, '__xwebPortMessage', { value: (id, items, ids) => {
    const p = portsById.get(id), ports = ids.map(takePort);
    if (!p) return;
    let data;
    try { data = wire.decode(items, ports); } catch (e) { p.dispatchEvent(new MessageEvent('messageerror', {})); return; }
    p._take(data, ports);
  }, configurable: true });
  class MessageChannel {
    constructor() {
      this.port1 = new MessagePort(portKey);
      this.port2 = new MessagePort(portKey);
      this.port1._other = this.port2;
      this.port2._other = this.port1;
    }
  }
  // BroadcastChannel: to the other channels of that name in this page.
  const channels = new Map();
  class BroadcastChannel extends EventTarget {
    constructor(name) {
      super();
      this.name = String(name); this.onmessage = null; this.onmessageerror = null; this._closed = false;
      if (!channels.has(this.name)) channels.set(this.name, new Set());
      channels.get(this.name).add(this);
    }
    postMessage(data) {
      if (this._closed) throw new DOMException('the channel is closed', 'InvalidStateError');
      for (const other of channels.get(this.name) || []) {
        if (other === this) continue;
        const copy = structuredClone(data);
        queueTask(() => {
          if (other._closed) return;
          const e = new MessageEvent('message', { data: copy, origin: '' });
          other.dispatchEvent(e);   // (its onmessage too)
        });
      }
    }
    close() { this._closed = true; channels.get(this.name)?.delete(this); }
  }
  const reportError = (x) => setTimeout(() => { throw x; }, 0);
  // 2D canvas: CanvasRenderingContext2D, Path2D, CanvasGradient and ImageData. State,
  // transforms and paths live here; shapes go to the native side as polygons in canvas
  // pixels (__xwebCanvas2d), which keeps each canvas's bitmap.
  if (global.__xwebCanvas2d && typeof HTMLCanvasElement === 'function') {
    const N = global.__xwebCanvas2d;
    delete global.__xwebCanvas2d;
    // (A worker's document goes from its scope, but there is one.)
    const ownDocument = document;
    const newCanvas = () => ownDocument.createElement('canvas');
    // OffscreenCanvas (below): a canvas by another class.
    const isCanvas = (v) => v instanceof HTMLCanvasElement || (v instanceof OffscreenCanvas && isLive(v));
    // What was read of a canvas; nothing, when another site's picture is on it.
    const readable = got => {
      if (got === null) throw new DOMException('The canvas has been tainted by cross-origin data.', 'SecurityError');
      return got;
    };
    N.blobLookup(url => {
      const b = blobUrls.get(String(url));
      return b ? [b[bytes], b.type] : null;
    });
    const mul = (m, n) => [m[0] * n[0] + m[2] * n[1], m[1] * n[0] + m[3] * n[1], m[0] * n[2] + m[2] * n[3],
                           m[1] * n[2] + m[3] * n[3], m[0] * n[4] + m[2] * n[5] + m[4], m[1] * n[4] + m[3] * n[5] + m[5]];
    const scaleOf = (m) => Math.sqrt(Math.abs(m[0] * m[3] - m[1] * m[2])) || 1;
    const finite = (...xs) => xs.every(Number.isFinite);

    // Subpaths in canvas pixels, built through a transform.
    class Builder {
      constructor() { this.subs = []; this.cur = null; this.last = null; this.start = null; }
      _pt(m, x, y) { return [m[0] * x + m[2] * y + m[4], m[1] * x + m[3] * y + m[5]]; }
      moveTo(m, x, y) {
        const p = this._pt(m, x, y);
        this.cur = { pts: [p[0], p[1]], closed: false };
        this.subs.push(this.cur);
        this.last = [x, y]; this.start = [x, y];
      }
      ensure(m, x, y) { if (!this.cur) this.moveTo(m, x, y); }
      lineTo(m, x, y) {
        if (!this.cur) { this.moveTo(m, x, y); return; }
        const p = this._pt(m, x, y);
        this.cur.pts.push(p[0], p[1]);
        this.last = [x, y];
      }
      closePath() {
        if (!this.cur) return;
        this.cur.closed = true;
        if (this.start) { const s = this.start; this.cur = null; this.lastClosed = s; this.last = s; }
      }
      _resume(m) { if (!this.cur && this.last) this.moveTo(m, this.last[0], this.last[1]); }
      _steps(m, len) { return Math.max(4, Math.min(256, Math.ceil(len * scaleOf(m) / 3))); }
      quadraticCurveTo(m, cx, cy, x, y) {
        this._resume(m);
        if (!this.last) { this.moveTo(m, cx, cy); }
        const [x0, y0] = this.last;
        const n = this._steps(m, Math.hypot(cx - x0, cy - y0) + Math.hypot(x - cx, y - cy));
        for (let i = 1; i <= n; i++) {
          const t = i / n, u = 1 - t;
          this.lineTo(m, u * u * x0 + 2 * u * t * cx + t * t * x, u * u * y0 + 2 * u * t * cy + t * t * y);
        }
      }
      bezierCurveTo(m, c1x, c1y, c2x, c2y, x, y) {
        this._resume(m);
        if (!this.last) { this.moveTo(m, c1x, c1y); }
        const [x0, y0] = this.last;
        const n = this._steps(m, Math.hypot(c1x - x0, c1y - y0) + Math.hypot(c2x - c1x, c2y - c1y) + Math.hypot(x - c2x, y - c2y));
        for (let i = 1; i <= n; i++) {
          const t = i / n, u = 1 - t;
          this.lineTo(m, u * u * u * x0 + 3 * u * u * t * c1x + 3 * u * t * t * c2x + t * t * t * x,
                         u * u * u * y0 + 3 * u * u * t * c1y + 3 * u * t * t * c2y + t * t * t * y);
        }
      }
      ellipse(m, cx, cy, rx, ry, rot, a0, a1, ccw) {
        if (rx < 0 || ry < 0) throw new DOMException('the radius is negative', 'IndexSizeError');
        const tau = Math.PI * 2;
        let sweep = a1 - a0;
        if (!ccw) { if (sweep >= tau) sweep = tau; else { sweep %= tau; if (sweep < 0) sweep += tau; if (sweep === 0 && a1 !== a0) sweep = tau; } }
        else { if (-sweep >= tau) sweep = -tau; else { sweep %= tau; if (sweep > 0) sweep -= tau; if (sweep === 0 && a1 !== a0) sweep = -tau; } }
        const n = Math.max(2, Math.min(512, Math.ceil(Math.abs(sweep) * Math.max(rx, ry) * scaleOf(m) / 3)));
        const cr = Math.cos(rot), sr = Math.sin(rot);
        const at = (a) => { const ex = rx * Math.cos(a), ey = ry * Math.sin(a); return [cx + ex * cr - ey * sr, cy + ex * sr + ey * cr]; };
        const s = at(a0);
        if (this.cur) this.lineTo(m, s[0], s[1]); else this.moveTo(m, s[0], s[1]);
        for (let i = 1; i <= n; i++) { const p = at(a0 + sweep * i / n); this.lineTo(m, p[0], p[1]); }
      }
      arcTo(m, x1, y1, x2, y2, r) {
        if (r < 0) throw new DOMException('the radius is negative', 'IndexSizeError');
        this._resume(m);
        if (!this.last) { this.moveTo(m, x1, y1); return; }
        const [x0, y0] = this.last;
        const d0 = [x0 - x1, y0 - y1], d2 = [x2 - x1, y2 - y1];
        const l0 = Math.hypot(...d0), l2 = Math.hypot(...d2);
        const cross = d0[0] * d2[1] - d0[1] * d2[0];
        if (l0 === 0 || l2 === 0 || r === 0 || Math.abs(cross) < 1e-9) { this.lineTo(m, x1, y1); return; }
        const angle = Math.acos(Math.max(-1, Math.min(1, (d0[0] * d2[0] + d0[1] * d2[1]) / (l0 * l2))));
        const t = r / Math.tan(angle / 2);
        const p0 = [x1 + d0[0] / l0 * t, y1 + d0[1] / l0 * t], p2 = [x1 + d2[0] / l2 * t, y1 + d2[1] / l2 * t];
        const bis = [d0[0] / l0 + d2[0] / l2, d0[1] / l0 + d2[1] / l2], bl = Math.hypot(...bis);
        const h = r / Math.sin(angle / 2);
        const c = [x1 + bis[0] / bl * h, y1 + bis[1] / bl * h];
        const a0 = Math.atan2(p0[1] - c[1], p0[0] - c[0]), a1 = Math.atan2(p2[1] - c[1], p2[0] - c[0]);
        this.lineTo(m, p0[0], p0[1]);
        this.ellipse(m, c[0], c[1], r, r, 0, a0, a1, cross > 0);
      }
      rect(m, x, y, w, h) {
        this.moveTo(m, x, y); this.lineTo(m, x + w, y); this.lineTo(m, x + w, y + h); this.lineTo(m, x, y + h); this.closePath();
        this.last = [x, y]; this.start = [x, y];
      }
      roundRect(m, x, y, w, h, radii = 0) {
        const list = Array.isArray(radii) ? radii : [radii];
        const r = list.map(v => typeof v === 'object' && v ? Math.min(v.x ?? 0, v.y ?? 0) : +v || 0);
        const [tl, tr, br, bl] = r.length === 1 ? [r[0], r[0], r[0], r[0]] : r.length === 2 ? [r[0], r[1], r[0], r[1]]
                               : r.length === 3 ? [r[0], r[1], r[2], r[1]] : r.slice(0, 4);
        const k = Math.min(1, Math.abs(w) / Math.max(1e-9, tl + tr, bl + br), Math.abs(h) / Math.max(1e-9, tl + bl, tr + br));
        const q = (v) => Math.max(0, v * k);
        this.moveTo(m, x + q(tl), y);
        this.lineTo(m, x + w - q(tr), y); if (q(tr)) this.ellipse(m, x + w - q(tr), y + q(tr), q(tr), q(tr), 0, -Math.PI / 2, 0, false);
        this.lineTo(m, x + w, y + h - q(br)); if (q(br)) this.ellipse(m, x + w - q(br), y + h - q(br), q(br), q(br), 0, 0, Math.PI / 2, false);
        this.lineTo(m, x + q(bl), y + h); if (q(bl)) this.ellipse(m, x + q(bl), y + h - q(bl), q(bl), q(bl), 0, Math.PI / 2, Math.PI, false);
        this.lineTo(m, x, y + q(tl)); if (q(tl)) this.ellipse(m, x + q(tl), y + q(tl), q(tl), q(tl), 0, Math.PI, Math.PI * 1.5, false);
        this.closePath();
        this.last = [x, y]; this.start = [x, y];
      }
      // As the native side takes them.
      packed() {
        let total = 0;
        for (const s of this.subs) total += s.pts.length;
        const pts = new Float32Array(total), counts = new Int32Array(this.subs.length), closed = new Int32Array(this.subs.length);
        let at = 0;
        this.subs.forEach((s, i) => { pts.set(s.pts, at); at += s.pts.length; counts[i] = s.pts.length / 2; closed[i] = s.closed ? 1 : 0; });
        return { pts, counts, closed };
      }
      contains(x, y, evenOdd) {
        let wind = 0;
        for (const s of this.subs) {
          const p = s.pts, n = p.length / 2;
          for (let i = 0; i < n; i++) {
            const x0 = p[i * 2], y0 = p[i * 2 + 1], x1 = p[((i + 1) % n) * 2], y1 = p[((i + 1) % n) * 2 + 1];
            if ((y0 <= y) !== (y1 <= y)) {
              const cx = x0 + (y - y0) / (y1 - y0) * (x1 - x0);
              if (cx > x) wind += y1 > y0 ? 1 : -1;
            }
          }
        }
        return evenOdd ? (wind & 1) === 1 : wind !== 0;
      }
    }

    // Path2D: commands, replayed through whatever transform it's drawn under.
    const SVG_CMD = /([MmLlHhVvCcSsQqTtAaZz])([^MmLlHhVvCcSsQqTtAaZz]*)/g;
    class Path2D {
      constructor(from) {
        this._cmds = [];
        if (from instanceof Path2D) this._cmds = from._cmds.slice();
        else if (typeof from === 'string') this._svg(from);
      }
      _svg(d) {
        let x = 0, y = 0, sx = 0, sy = 0, lc = null, lq = null;
        for (const [, c, rest] of d.matchAll(SVG_CMD)) {
          const v = (rest.match(/-?(?:\d+\.?\d*|\.\d+)(?:e[-+]?\d+)?/gi) || []).map(Number);
          const rel = c === c.toLowerCase(), C = c.toUpperCase();
          const take = (k, f) => { if (k === 0) { f([]); return; } for (let i = 0; i + k <= v.length; i += k) f(v.slice(i, i + k)); };
          if (C === 'Z') { this.closePath(); x = sx; y = sy; lc = lq = null; continue; }
          take({ M: 2, L: 2, H: 1, V: 1, C: 6, S: 4, Q: 4, T: 2, A: 7 }[C], (a) => {
            const ox = rel ? x : 0, oy = rel ? y : 0;
            switch (C) {
              case 'M': x = ox + a[0]; y = oy + a[1]; sx = x; sy = y; this.moveTo(x, y); lc = lq = null; break;
              case 'L': x = ox + a[0]; y = oy + a[1]; this.lineTo(x, y); lc = lq = null; break;
              case 'H': x = (rel ? x : 0) + a[0]; this.lineTo(x, y); lc = lq = null; break;
              case 'V': y = (rel ? y : 0) + a[0]; this.lineTo(x, y); lc = lq = null; break;
              case 'C': this.bezierCurveTo(ox + a[0], oy + a[1], ox + a[2], oy + a[3], ox + a[4], oy + a[5]); lc = [ox + a[2], oy + a[3]]; x = ox + a[4]; y = oy + a[5]; lq = null; break;
              case 'S': { const c1 = lc ? [2 * x - lc[0], 2 * y - lc[1]] : [x, y]; this.bezierCurveTo(c1[0], c1[1], ox + a[0], oy + a[1], ox + a[2], oy + a[3]); lc = [ox + a[0], oy + a[1]]; x = ox + a[2]; y = oy + a[3]; lq = null; break; }
              case 'Q': this.quadraticCurveTo(ox + a[0], oy + a[1], ox + a[2], oy + a[3]); lq = [ox + a[0], oy + a[1]]; x = ox + a[2]; y = oy + a[3]; lc = null; break;
              case 'T': { const q = lq ? [2 * x - lq[0], 2 * y - lq[1]] : [x, y]; this.quadraticCurveTo(q[0], q[1], ox + a[0], oy + a[1]); lq = q; x = ox + a[0]; y = oy + a[1]; lc = null; break; }
              case 'A': {
                // The SVG arc, through its centre (implementation notes F.6.5).
                const x2 = ox + a[5], y2 = oy + a[6];
                let rx = Math.abs(a[0]), ry = Math.abs(a[1]);
                const phi = a[2] * Math.PI / 180, fa = !!a[3], fs = !!a[4];
                if (!rx || !ry) { this.lineTo(x2, y2); x = x2; y = y2; break; }
                const cp = Math.cos(phi), sp = Math.sin(phi), dx = (x - x2) / 2, dy = (y - y2) / 2;
                const x1p = cp * dx + sp * dy, y1p = -sp * dx + cp * dy;
                const lam = x1p * x1p / (rx * rx) + y1p * y1p / (ry * ry);
                if (lam > 1) { rx *= Math.sqrt(lam); ry *= Math.sqrt(lam); }
                const num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p, den = rx * rx * y1p * y1p + ry * ry * x1p * x1p;
                const k = (fa === fs ? -1 : 1) * Math.sqrt(Math.max(0, num / den));
                const cxp = k * rx * y1p / ry, cyp = -k * ry * x1p / rx;
                const cx = cp * cxp - sp * cyp + (x + x2) / 2, cy = sp * cxp + cp * cyp + (y + y2) / 2;
                const ang = (ux, uy, vx, vy) => Math.atan2(ux * vy - uy * vx, ux * vx + uy * vy);
                const t1 = ang(1, 0, (x1p - cxp) / rx, (y1p - cyp) / ry);
                let dt = ang((x1p - cxp) / rx, (y1p - cyp) / ry, (-x1p - cxp) / rx, (-y1p - cyp) / ry);
                if (!fs && dt > 0) dt -= 2 * Math.PI; else if (fs && dt < 0) dt += 2 * Math.PI;
                this.ellipse(cx, cy, rx, ry, phi, t1, t1 + dt, dt < 0);
                x = x2; y = y2; lc = lq = null;
                break;
              }
            }
          });
        }
      }
      addPath(p, t) {
        if (!(p instanceof Path2D)) throw new TypeError('addPath needs a Path2D');
        const m = t ? [t.a ?? t.m11 ?? 1, t.b ?? t.m12 ?? 0, t.c ?? t.m21 ?? 0, t.d ?? t.m22 ?? 1, t.e ?? t.m41 ?? 0, t.f ?? t.m42 ?? 0] : null;
        for (const c of p._cmds) this._cmds.push(m ? { op: 'withMatrix', m, cmd: c } : c);
      }
      _replay(b, m) {
        for (const c of this._cmds) {
          if (c.op === 'withMatrix') { b[c.cmd.op](mul(m, c.m), ...c.cmd.args); continue; }
          if (c.op === 'closePath') b.closePath(); else b[c.op](m, ...c.args);
        }
      }
    }
    for (const op of ['moveTo', 'lineTo', 'quadraticCurveTo', 'bezierCurveTo', 'arcTo', 'rect', 'roundRect', 'ellipse'])
      Path2D.prototype[op] = function (...args) { if (args.slice(0, op === 'roundRect' ? 4 : args.length).every(v => typeof v !== 'number' || Number.isFinite(v))) this._cmds.push({ op, args }); };
    Path2D.prototype.arc = function (x, y, r, a0, a1, ccw = false) { this._cmds.push({ op: 'ellipse', args: [x, y, r, r, 0, a0, a1, !!ccw] }); };
    Path2D.prototype.closePath = function () { this._cmds.push({ op: 'closePath', args: [] }); };

    const patternKey = {}, patterns = new WeakMap();   // a pattern's: {tile (a canvas), repeat (across 1, down 2), at}
    class CanvasGradient {
      constructor(kind, coords) { this._kind = kind; this._coords = coords; this._stops = []; }
      addColorStop(offset, color) {
        offset = +offset;
        if (!(offset >= 0 && offset <= 1)) throw new DOMException('the offset is out of range', 'IndexSizeError');
        this._stops.push([offset, String(color)]);
      }
    }
    class CanvasPattern {
      constructor(key, tile, repeat) {
        if (key !== patternKey) throw new TypeError('Illegal constructor');
        patterns.set(this, { tile, repeat, at: new Float32Array([1, 0, 0, 1, 0, 0]) });
      }
      setTransform(t) {
        const m = t === undefined || t === null ? [1, 0, 0, 1, 0, 0]
          : [t.a ?? t.m11 ?? 1, t.b ?? t.m12 ?? 0, t.c ?? t.m21 ?? 0, t.d ?? t.m22 ?? 1, t.e ?? t.m41 ?? 0, t.f ?? t.m42 ?? 0].map(Number);
        if (finite(...m)) patterns.set(this, Object.assign({}, patterns.get(this), { at: new Float32Array(m) }));
      }
    }

    class ImageData {
      constructor(a, b, c) {
        if (a instanceof Uint8ClampedArray) {
          const w = b >>> 0, h = c === undefined ? a.length / 4 / w : c >>> 0;
          if (!w || a.length !== w * h * 4) throw new DOMException('the data is the wrong size', 'IndexSizeError');
          this.data = a; this.width = w; this.height = h;
        } else {
          const w = a >>> 0, h = b >>> 0;
          if (!w || !h) throw new DOMException('the size is zero', 'IndexSizeError');
          this.data = new Uint8ClampedArray(w * h * 4); this.width = w; this.height = h;
        }
        this.colorSpace = 'srgb';
      }
    }

    const CAPS = { butt: 0, round: 1, square: 2 }, JOINS = { miter: 0, round: 1, bevel: 2 };
    const fresh = () => ({ m: [1, 0, 0, 1, 0, 0], fill: '#000000', stroke: '#000000', alpha: 1, lineWidth: 1, cap: 'butt', join: 'miter',
                           miter: 10, dash: [], dashOffset: 0, font: '10px sans-serif', textAlign: 'start', textBaseline: 'alphabetic',
                           direction: 'inherit', composite: 'source-over', smoothing: true, smoothingQuality: 'low', shadowBlur: 0,
                           shadowColor: 'rgba(0, 0, 0, 0)', shadowOffsetX: 0, shadowOffsetY: 0, filter: 'none', letterSpacing: '0px',
                           clips: [] });
    const styleValue = (v) => {
      if (v instanceof CanvasGradient) return { kind: v._kind, coords: new Float32Array(v._coords), stops: v._stops };
      return v instanceof CanvasPattern ? patterns.get(v) : v;
    };
    // (#F00 is given back as #ff0000.)
    const said = (v) => typeof v !== 'string' || v[0] !== '#' ? v : (v.length === 4 ? '#' + v[1] + v[1] + v[2] + v[2] + v[3] + v[3] : v).toLowerCase();
    class TextMetrics {}
    global.TextMetrics = TextMetrics;
    Object.defineProperty(global, 'TextMetrics', { enumerable: false });
    const metrics = (m) => Object.assign(Object.create(TextMetrics.prototype), m);
    const fontSize = (font) => { const m = /(\d*\.?\d+)px/.exec(font); return m ? +m[1] : 10; };

    class CanvasRenderingContext2D {
      constructor(canvas, key) {
        if (key !== ctxKey) throw new TypeError('Illegal constructor');
        this.canvas = canvas; this._s = fresh(); this._stack = []; this._path = new Builder();
      }
      // State.
      save() { const s = this._s; this._stack.push(Object.assign({}, s, { m: s.m.slice(), dash: s.dash.slice(), clips: s.clips.slice() })); }
      restore() {
        if (!this._stack.length) return;
        const had = this._s.clips.length, op = this._s.composite;
        this._s = this._stack.pop();
        if (had !== this._s.clips.length) this._reclip();
        if (op !== this._s.composite) N.composite(this.canvas, this._s.composite);
      }
      reset() { this._s = fresh(); this._stack = []; this._path = new Builder(); N.reset(this.canvas); }
      isContextLost() { return false; }
      getContextAttributes() { return { alpha: true, colorSpace: 'srgb', desynchronized: false, willReadFrequently: false }; }
      _reclip() {
        N.unclip(this.canvas);
        for (const c of this._s.clips) N.clip(this.canvas, c.pts, c.counts, c.evenOdd);
      }
      // Transforms.
      scale(x, y) { if (finite(x, y)) this._s.m = mul(this._s.m, [x, 0, 0, y, 0, 0]); }
      rotate(a) { if (finite(a)) { const c = Math.cos(a), s = Math.sin(a); this._s.m = mul(this._s.m, [c, s, -s, c, 0, 0]); } }
      translate(x, y) { if (finite(x, y)) this._s.m = mul(this._s.m, [1, 0, 0, 1, x, y]); }
      transform(a, b, c, d, e, f) { if (finite(a, b, c, d, e, f)) this._s.m = mul(this._s.m, [a, b, c, d, e, f]); }
      setTransform(a, b, c, d, e, f) {
        if (a && typeof a === 'object') { const t = a; this._s.m = [t.a ?? t.m11 ?? 1, t.b ?? t.m12 ?? 0, t.c ?? t.m21 ?? 0, t.d ?? t.m22 ?? 1, t.e ?? t.m41 ?? 0, t.f ?? t.m42 ?? 0]; return; }
        if (a === undefined) { this._s.m = [1, 0, 0, 1, 0, 0]; return; }
        if (finite(a, b, c, d, e, f)) this._s.m = [a, b, c, d, e, f];
      }
      resetTransform() { this._s.m = [1, 0, 0, 1, 0, 0]; }
      getTransform() {
        const [a, b, c, d, e, f] = this._s.m;
        return typeof DOMMatrix === 'function' ? new DOMMatrix([a, b, c, d, e, f]) : { a, b, c, d, e, f, is2D: true, isIdentity: a === 1 && !b && !c && d === 1 && !e && !f };
      }
      // Styles.
      get fillStyle() { return said(this._s.fill); }
      set fillStyle(v) { if (typeof v === 'string' || v instanceof CanvasGradient || v instanceof CanvasPattern) this._s.fill = v; }
      get strokeStyle() { return said(this._s.stroke); }
      set strokeStyle(v) { if (typeof v === 'string' || v instanceof CanvasGradient || v instanceof CanvasPattern) this._s.stroke = v; }
      get globalAlpha() { return this._s.alpha; }
      set globalAlpha(v) { v = +v; if (v >= 0 && v <= 1) this._s.alpha = v; }
      get lineWidth() { return this._s.lineWidth; }
      set lineWidth(v) { v = +v; if (v > 0 && Number.isFinite(v)) this._s.lineWidth = v; }
      get lineCap() { return this._s.cap; }
      set lineCap(v) { if (v in CAPS) this._s.cap = v; }
      get lineJoin() { return this._s.join; }
      set lineJoin(v) { if (v in JOINS) this._s.join = v; }
      get miterLimit() { return this._s.miter; }
      set miterLimit(v) { v = +v; if (v > 0 && Number.isFinite(v)) this._s.miter = v; }
      setLineDash(d) { if (Array.isArray(d) && d.every(x => Number.isFinite(+x) && +x >= 0)) this._s.dash = (d.length % 2 ? d.concat(d) : d.slice()).map(Number); }
      getLineDash() { return this._s.dash.slice(); }
      get lineDashOffset() { return this._s.dashOffset; }
      set lineDashOffset(v) { if (Number.isFinite(+v)) this._s.dashOffset = +v; }
      createLinearGradient(x0, y0, x1, y1) { return new CanvasGradient('linear', [x0, y0, x1, y1]); }
      createRadialGradient(x0, y0, r0, x1, y1, r1) {
        if (r0 < 0 || r1 < 0) throw new DOMException('the radius is negative', 'IndexSizeError');
        return new CanvasGradient('radial', [x0, y0, r0, x1, y1, r1]);
      }
      createConicGradient(a, x, y) { return new CanvasGradient('conic', [a, x, y]); }
      // (Its picture as it is now, on a canvas of its own.)
      createPattern(src, repetition) {
        const kind = repetition === null || repetition === '' ? 'repeat' : String(repetition);
        const repeat = { 'repeat': 3, 'repeat-x': 1, 'repeat-y': 2, 'no-repeat': 0 }[kind];
        if (repeat === undefined) throw new DOMException("Failed to execute 'createPattern' on 'CanvasRenderingContext2D': The provided type ('" + kind + "') is not one of 'repeat', 'no-repeat', 'repeat-x', or 'repeat-y'.", 'SyntaxError');
        const isVideo = typeof HTMLVideoElement === 'function' && src instanceof HTMLVideoElement;
        const isImage = isVideo || (typeof HTMLImageElement === 'function' && src instanceof HTMLImageElement);
        const from = src && isCanvas(src._xwebBitmapOf) ? src._xwebBitmapOf : src;
        if (!isImage && !isCanvas(from)) throw new TypeError("Failed to execute 'createPattern' on 'CanvasRenderingContext2D': parameter 1 is not a picture.");
        const [w, h] = isImage ? N.imageSize(isVideo ? N.videoKey(src) : src.currentSrc || src.src) : N.size(from);
        if (!w || !h) {
          if (isImage) return null;   // not loaded (yet)
          throw new DOMException("Failed to execute 'createPattern' on 'CanvasRenderingContext2D': The canvas has no size.", 'InvalidStateError');
        }
        const tile = document.createElement('canvas');
        tile.width = w; tile.height = h;
        tile.getContext('2d').drawImage(src, 0, 0);
        return new CanvasPattern(patternKey, tile, repeat);
      }
      // Paths.
      beginPath() { this._path = new Builder(); }
      closePath() { this._path.closePath(); }
      moveTo(x, y) { if (finite(x, y)) this._path.moveTo(this._s.m, x, y); }
      lineTo(x, y) { if (finite(x, y)) this._path.lineTo(this._s.m, x, y); }
      quadraticCurveTo(a, b, x, y) { if (finite(a, b, x, y)) this._path.quadraticCurveTo(this._s.m, a, b, x, y); }
      bezierCurveTo(a, b, c, d, x, y) { if (finite(a, b, c, d, x, y)) this._path.bezierCurveTo(this._s.m, a, b, c, d, x, y); }
      arc(x, y, r, a0, a1, ccw = false) { if (finite(x, y, r, a0, a1)) this._path.ellipse(this._s.m, x, y, r, r, 0, a0, a1, !!ccw); }
      arcTo(x1, y1, x2, y2, r) { if (finite(x1, y1, x2, y2, r)) this._path.arcTo(this._s.m, x1, y1, x2, y2, r); }
      ellipse(x, y, rx, ry, rot, a0, a1, ccw = false) { if (finite(x, y, rx, ry, rot, a0, a1)) this._path.ellipse(this._s.m, x, y, rx, ry, rot, a0, a1, !!ccw); }
      rect(x, y, w, h) { if (finite(x, y, w, h)) this._path.rect(this._s.m, x, y, w, h); }
      roundRect(x, y, w, h, r) { if (finite(x, y, w, h)) this._path.roundRect(this._s.m, x, y, w, h, r); }
      _shape(path) {
        if (path instanceof Path2D) { const b = new Builder(); path._replay(b, this._s.m); return b; }
        return this._path;
      }
      // A Path2D's points in canvas pixels, packed. Its curves are flattened once, in its own
      // units, as finely as a scale a little over the one it's drawn at needs (scales in
      // steps of a half power of two), kept with it, and then only transformed: docker.com's
      // hero drew ~2000 shapes a frame, each a little differently scaled, each flattened
      // again (400 ms a frame; its intro, run by frames, took 25 s to show).
      _pathPacked(path) {
        const m = this._s.m, step = Math.ceil(Math.log2(scaleOf(m)) * 2);
        const k = Number.isFinite(step) ? 2 ** (step / 2) : 1;
        let flat = path._flat;
        if (!flat || flat.n !== path._cmds.length) flat = path._flat = { n: path._cmds.length, at: new Map() };
        let c = flat.at.get(k);
        if (!c) {
          const b = new Builder();
          path._replay(b, [k, 0, 0, k, 0, 0]);
          c = b.packed();
          for (let i = 0; i < c.pts.length; i++) c.pts[i] /= k;
          if (flat.at.size >= 8) flat.at.clear();
          flat.at.set(k, c);
        }
        const { pts, counts, closed } = c, out = new Float32Array(pts.length);
        const [a, b, cc, d, e, f] = m;
        for (let i = 0; i < pts.length; i += 2) {
          const x = pts[i], y = pts[i + 1];
          out[i] = a * x + cc * y + e;
          out[i + 1] = b * x + d * y + f;
        }
        return { pts: out, counts, closed };
      }
      _dashed(b) {
        const dash = this._s.dash;
        if (!dash.length || dash.every(d => d === 0)) return b;
        // Dashes along each subpath, in canvas pixels.
        const k = scaleOf(this._s.m), out = new Builder(), I = [1, 0, 0, 1, 0, 0];
        for (const s of b.subs) {
          const p = s.closed ? s.pts.concat(s.pts.slice(0, 2)) : s.pts;
          let di = 0, left = dash[0] * k, on = true;
          let off = (this._s.dashOffset * k) % (dash.reduce((x, y) => x + y, 0) * k);
          while (off > 0) { const take = Math.min(off, left); off -= take; left -= take; if (left <= 0) { di = (di + 1) % dash.length; left = dash[di] * k; on = !on; } }
          if (on) out.moveTo(I, p[0], p[1]);
          for (let i = 2; i < p.length; i += 2) {
            let x0 = p[i - 2], y0 = p[i - 1];
            const x1 = p[i], y1 = p[i + 1];
            let seg = Math.hypot(x1 - x0, y1 - y0);
            while (seg > 0) {
              const take = Math.min(seg, left), t = take / seg;
              const nx = x0 + (x1 - x0) * t, ny = y0 + (y1 - y0) * t;
              if (on) out.lineTo(I, nx, ny);
              x0 = nx; y0 = ny; seg -= take; left -= take;
              if (left <= 1e-9) { di = (di + 1) % dash.length; left = dash[di] * k; on = !on; if (on) out.moveTo(I, x0, y0); else out.cur = null; }
            }
          }
        }
        return out;
      }
      fill(a, b) {
        const path = a instanceof Path2D ? a : null, rule = path ? b : a;
        const { pts, counts } = path ? this._pathPacked(path) : this._path.packed();
        if (counts.length) N.fill(this.canvas, pts, counts, rule === 'evenodd', styleValue(this._s.fill), new Float32Array(this._s.m), this._s.alpha);
      }
      stroke(path) {
        const dashed = this._s.dash.length && !this._s.dash.every(d => d === 0);
        const { pts, counts, closed } = path instanceof Path2D && !dashed ? this._pathPacked(path) : this._dashed(this._shape(path instanceof Path2D ? path : null)).packed();
        if (counts.length)
          N.stroke(this.canvas, pts, counts, closed, this._s.lineWidth * scaleOf(this._s.m), CAPS[this._s.cap], JOINS[this._s.join], this._s.miter,
                   styleValue(this._s.stroke), new Float32Array(this._s.m), this._s.alpha);
      }
      clip(a, b) {
        const path = a instanceof Path2D ? a : null, rule = path ? b : a;
        const { pts, counts } = path ? this._pathPacked(path) : this._path.packed();
        const c = { pts, counts, evenOdd: rule === 'evenodd' };
        this._s.clips = this._s.clips.concat([c]);
        N.clip(this.canvas, pts, counts, c.evenOdd);
      }
      isPointInPath(a, b, c, d) {
        const path = a instanceof Path2D ? a : null;
        const [x, y, rule] = path ? [b, c, d] : [a, b, c];
        return this._shape(path).contains(+x, +y, rule === 'evenodd');
      }
      isPointInStroke(a, b, c) {
        const path = a instanceof Path2D ? a : null, [x, y] = path ? [+b, +c] : [+a, +b];
        if (!finite(x, y)) return false;
        const dashed = this._s.dash.length && !this._s.dash.every(d => d === 0);
        const { pts, counts, closed } = path && !dashed ? this._pathPacked(path) : this._dashed(this._shape(path)).packed();
        return counts.length > 0 && N.strokeHas(this.canvas, pts, counts, closed, this._s.lineWidth * scaleOf(this._s.m), CAPS[this._s.cap], JOINS[this._s.join], this._s.miter, x, y);
      }
      // Rectangles.
      fillRect(x, y, w, h) {
        if (!finite(x, y, w, h)) return;
        const b = new Builder(); b.rect(this._s.m, x, y, w, h);
        const { pts, counts } = b.packed();
        N.fill(this.canvas, pts, counts, false, styleValue(this._s.fill), new Float32Array(this._s.m), this._s.alpha);
      }
      strokeRect(x, y, w, h) {
        if (!finite(x, y, w, h)) return;
        const saved = this._path; this._path = new Builder(); this._path.rect(this._s.m, x, y, w, h);
        this.stroke(); this._path = saved;
      }
      clearRect(x, y, w, h) {
        if (!finite(x, y, w, h)) return;
        const m = this._s.m, xs = [], ys = [];
        for (const [px, py] of [[x, y], [x + w, y], [x, y + h], [x + w, y + h]]) { xs.push(m[0] * px + m[2] * py + m[4]); ys.push(m[1] * px + m[3] * py + m[5]); }
        const x0 = Math.min(...xs), y0 = Math.min(...ys);
        N.clearRect(this.canvas, x0, y0, Math.max(...xs) - x0, Math.max(...ys) - y0);
      }
      // Pixels.
      createImageData(a, b) { return a instanceof ImageData ? new ImageData(a.width, a.height) : new ImageData(Math.abs(a | 0), Math.abs(b | 0)); }
      getImageData(x, y, w, h) {
        if (!w || !h) throw new DOMException('the size is zero', 'IndexSizeError');
        if (w < 0) { x += w; w = -w; }
        if (h < 0) { y += h; h = -h; }
        const buf = readable(N.read(this.canvas, x | 0, y | 0, w | 0, h | 0));
        return new ImageData(new Uint8ClampedArray(buf), w | 0, h | 0);
      }
      putImageData(img, dx, dy, sx, sy, sw, sh) {
        if (!(img instanceof ImageData)) throw new TypeError('putImageData needs ImageData');
        if (sx === undefined) { N.write(this.canvas, img.data, img.width, img.height, dx | 0, dy | 0); return; }
        // Only the dirty rectangle: copy it out first.
        sx |= 0; sy |= 0; sw |= 0; sh |= 0;
        if (sw < 0) { sx += sw; sw = -sw; }
        if (sh < 0) { sy += sh; sh = -sh; }
        sx = Math.max(0, sx); sy = Math.max(0, sy); sw = Math.min(sw, img.width - sx); sh = Math.min(sh, img.height - sy);
        if (sw <= 0 || sh <= 0) return;
        const part = new Uint8ClampedArray(sw * sh * 4);
        for (let r = 0; r < sh; r++) part.set(img.data.subarray(((sy + r) * img.width + sx) * 4, ((sy + r) * img.width + sx + sw) * 4), r * sw * 4);
        N.write(this.canvas, part, sw, sh, (dx | 0) + sx, (dy | 0) + sy);
      }
      // Pictures: other canvases (images aren't drawn yet).
      drawImage(src, ...a) {
        const isVideo = typeof HTMLVideoElement === 'function' && src instanceof HTMLVideoElement;
        const isImage = isVideo || (typeof HTMLImageElement === 'function' && src instanceof HTMLImageElement);
        const isBitmap = src && isCanvas(src._xwebBitmapOf);
        if (isBitmap) src = src._xwebBitmapOf;
        if (!isCanvas(src) && !isImage) {
          if (src && src instanceof SVGElement) return;
          throw new TypeError('drawImage needs an image, a video or a canvas');
        }
        // (A video's current frame is among the page's pictures, by a name of its own.)
        const url = isVideo ? N.videoKey(src) : isImage ? (src.currentSrc || src.src) : null;
        const [sw0, sh0] = isImage ? N.imageSize(url) : N.size(src);
        if (isImage && (!sw0 || !sh0)) return;   // not loaded (yet): nothing to draw
        let sx = 0, sy = 0, sw = sw0, sh = sh0, dx, dy, dw, dh;
        if (a.length <= 2) [dx, dy] = a, dw = sw, dh = sh;
        else if (a.length <= 4) [dx, dy, dw, dh] = a;
        else [sx, sy, sw, sh, dx, dy, dw, dh] = a;
        if (!finite(sx, sy, sw, sh, dx, dy, dw, dh) || !sw || !sh) return;
        // Source pixels onto the destination rectangle, then the current transform.
        const fit = [dw / sw, 0, 0, dh / sh, dx - sx * dw / sw, dy - sy * dh / sh];
        const m = new Float32Array(mul(this._s.m, fit));
        if (sx || sy || sw !== sw0 || sh !== sh0) {
          // Only part of the source: clip to where it lands.
          this.save();
          const b = new Builder(); b.rect(this._s.m, dx, dy, dw, dh);
          const { pts, counts } = b.packed();
          this._s.clips = this._s.clips.concat([{ pts, counts, evenOdd: false }]);
          N.clip(this.canvas, pts, counts, false);
          if (isImage) N.drawImage(this.canvas, url, m, this._s.alpha); else N.drawCanvas(this.canvas, src, m, this._s.alpha);
          this.restore();
          return;
        }
        if (isImage) N.drawImage(this.canvas, url, m, this._s.alpha); else N.drawCanvas(this.canvas, src, m, this._s.alpha);
      }
      // Text: measured roughly; not drawn yet.
      get font() { return this._s.font; }
      set font(v) { if (typeof v === 'string' && /\d/.test(v)) this._s.font = v; }
      get textAlign() { return this._s.textAlign; }
      set textAlign(v) { if (['start', 'end', 'left', 'right', 'center'].includes(v)) this._s.textAlign = v; }
      get textBaseline() { return this._s.textBaseline; }
      set textBaseline(v) { if (['top', 'hanging', 'middle', 'alphabetic', 'ideographic', 'bottom'].includes(v)) this._s.textBaseline = v; }
      measureText(text) {
        const size = fontSize(this._s.font);
        const got = N.measure(String(text), this._s.font);
        if (got) {
          const [w, asc, desc] = got;
          const left = this._s.textAlign === 'center' ? w / 2 : (this._s.textAlign === 'right' || this._s.textAlign === 'end') ? w : 0;
          return metrics({ width: w, actualBoundingBoxLeft: left, actualBoundingBoxRight: w - left, actualBoundingBoxAscent: asc, actualBoundingBoxDescent: desc,
                   fontBoundingBoxAscent: asc, fontBoundingBoxDescent: desc, emHeightAscent: asc, emHeightDescent: desc,
                   hangingBaseline: asc * 0.8, alphabeticBaseline: 0, ideographicBaseline: -desc });
        }
        let w = 0;
        for (const ch of String(text)) w += (ch.codePointAt(0) > 0x2e80 ? 1 : /[il.,:;'|!]/.test(ch) ? 0.28 : /[mwMW@]/.test(ch) ? 0.85 : 0.55) * size;
        return metrics({ width: w, actualBoundingBoxLeft: 0, actualBoundingBoxRight: w, actualBoundingBoxAscent: size * 0.72, actualBoundingBoxDescent: size * 0.2,
                 fontBoundingBoxAscent: size * 0.9, fontBoundingBoxDescent: size * 0.25, emHeightAscent: size * 0.8, emHeightDescent: size * 0.2,
                 hangingBaseline: size * 0.7, alphabeticBaseline: 0, ideographicBaseline: -size * 0.2 });
      }
      _text(text, x, y, maxWidth, style) {
        if (!finite(x, y)) return;
        const align = { left: -1, start: -1, center: 0, right: 1, end: 1 }[this._s.textAlign] ?? -1;
        const shift = { alphabetic: 0, ideographic: -1, bottom: -1, top: 1, hanging: 0.8, middle: 0.5 }[this._s.textBaseline] ?? 0;
        N.text(this.canvas, String(text).replace(/[\t\n\f\r]/g, ' '), this._s.font, x, y, align, shift, new Float32Array(this._s.m),
               styleValue(style), this._s.alpha, maxWidth === undefined ? NaN : +maxWidth);
      }
      fillText(text, x, y, maxWidth) { this._text(text, x, y, maxWidth, this._s.fill); }
      // Outlines of glyphs aren't drawn: their filling, in the stroke's colour, stands in.
      strokeText(text, x, y, maxWidth) { this._text(text, x, y, maxWidth, this._s.stroke); }
      drawFocusIfNeeded() {}
      scrollPathIntoView() {}
    }
    const ctxKey = {};
    for (const [k, def] of [['direction', 'inherit'], ['globalCompositeOperation', 'composite'], ['imageSmoothingEnabled', 'smoothing'],
                            ['imageSmoothingQuality', 'smoothingQuality'], ['shadowBlur', 'shadowBlur'], ['shadowColor', 'shadowColor'],
                            ['shadowOffsetX', 'shadowOffsetX'], ['shadowOffsetY', 'shadowOffsetY'], ['filter', 'filter'], ['letterSpacing', 'letterSpacing']]) {
      const key = def === 'inherit' ? 'direction' : def;
      if (k === 'globalCompositeOperation')   // (one that isn't an operator is ignored)
        Object.defineProperty(CanvasRenderingContext2D.prototype, k, { get() { return this._s[key]; }, set(v) { v = String(v); if (N.composite(this.canvas, v)) this._s[key] = v; }, configurable: true, enumerable: true });
      else Object.defineProperty(CanvasRenderingContext2D.prototype, k, { get() { return this._s[key]; }, set(v) { this._s[key] = v; }, configurable: true, enumerable: true });
    }

    const contexts = new WeakMap();
    const P = HTMLCanvasElement.prototype;
    P.getContext = function getContext(type) {
      if (type === 'bitmaprenderer') {
        let r = renderers.get(this);
        if (!r && !contexts.has(this)) renderers.set(this, r = new ImageBitmapRenderingContext(ctxKey, this));
        return r || null;
      }
      if (type !== '2d' || renderers.has(this)) return null;
      let c = contexts.get(this);
      if (!c) { c = new CanvasRenderingContext2D(this, ctxKey); contexts.set(this, c); }
      return c;
    };
    for (const [dim, fallback] of [['width', 300], ['height', 150]])
      Object.defineProperty(P, dim, {
        get() { const v = parseInt(this.getAttribute(dim), 10); return v >= 0 ? v : fallback; },
        set(v) {
          if (placeholders.has(this)) throw new DOMException(`Failed to set the '${dim}' property on 'HTMLCanvasElement': Cannot resize canvas after call to transferControlToOffscreen().`, 'InvalidStateError');
          this.setAttribute(dim, String(Math.max(0, v >>> 0)));
          const c = contexts.get(this);
          if (c) { c._s = fresh(); c._stack = []; c._path = new Builder(); }
          N.reset(this);
        },
        configurable: true, enumerable: true });
    P.toDataURL = function toDataURL() { return readable(N.dataUrl(this)); };
    P.toBlob = function toBlob(cb, type) {
      const bytes = readable(N.png(this));
      setTimeout(() => cb(new Blob([bytes], { type: 'image/png' })), 0);
    };
    P.captureStream = function () { throw new DOMException('canvas streams are not supported', 'NotSupportedError'); };

    // ImageBitmap: a canvas of its own, out of the document, which drawImage and
    // texImage2D take as they would the canvas.
    const bitmapKey = {};
    class ImageBitmap {
      constructor(key, canvas) {
        if (key !== bitmapKey) throw new TypeError('Illegal constructor');
        Object.defineProperty(this, '_xwebBitmapOf', { value: canvas, writable: true, configurable: true });
      }
      get width() { return this._xwebBitmapOf ? this._xwebBitmapOf.width : 0; }
      get height() { return this._xwebBitmapOf ? this._xwebBitmapOf.height : 0; }
      close() { const c = this._xwebBitmapOf; this._xwebBitmapOf = null; if (c) N.release(c); }
      get [Symbol.toStringTag]() { return 'ImageBitmap'; }
    }
    const bitmapOf = (canvas, sx, sy, sw, sh, opts) => {
      const w0 = canvas.width, h0 = canvas.height;
      const crop = sx !== undefined;
      if (crop && (!sw || !sh)) throw new RangeError('createImageBitmap: the source rectangle is empty');
      const rx = crop ? sx : 0, ry = crop ? sy : 0, rw = crop ? Math.abs(sw) : w0, rh = crop ? Math.abs(sh) : h0;
      const w = opts.resizeWidth > 0 ? opts.resizeWidth >>> 0 : opts.resizeHeight > 0 ? Math.round(rw * opts.resizeHeight / rh) : rw;
      const h = opts.resizeHeight > 0 ? opts.resizeHeight >>> 0 : opts.resizeWidth > 0 ? Math.round(rh * opts.resizeWidth / rw) : rh;
      const flip = opts.imageOrientation === 'flipY';
      if (!crop && w === w0 && h === h0 && !flip) return new ImageBitmap(bitmapKey, canvas);
      const out = newCanvas();
      out.width = w; out.height = h;
      const x = out.getContext('2d');
      if (flip) { x.translate(0, h); x.scale(1, -1); }
      x.drawImage(canvas, rx, ry, rw, rh, 0, 0, w, h);
      return new ImageBitmap(bitmapKey, out);
    };
    const createImageBitmap = function createImageBitmap(src, ...a) {
      const opts = a.length === 1 || a.length === 5 ? (a.pop() || {}) : {};
      const [sx, sy, sw, sh] = a;
      return new Promise((resolve, reject) => {
        const canvas = newCanvas();
        // (With premultiplyAlpha 'none', pixels given straight are kept so, for WebGL.)
        const done = (straight) => {
          try {
            const bitmap = bitmapOf(canvas, sx, sy, sw, sh, opts);
            if (opts.premultiplyAlpha === 'none') Object.defineProperty(bitmap, '_xwebNone', { value: true, configurable: true });
            if (straight && opts.premultiplyAlpha === 'none' && sx === undefined && bitmap.width === canvas.width && bitmap.height === canvas.height) {
              let px = straight;
              if (opts.imageOrientation === 'flipY') {
                const row = 4 * canvas.width;
                px = new Uint8Array(straight.length);
                for (let y = 0; y < canvas.height; y++) px.set(straight.subarray(y * row, (y + 1) * row), (canvas.height - 1 - y) * row);
              }
              Object.defineProperty(bitmap, '_xwebRaw', { value: px, configurable: true });
            }
            resolve(bitmap);
          } catch (e) { reject(e); }
        };
        if (src instanceof Blob) {
          src.arrayBuffer().then(buf => {
            const got = N.decode(new Uint8Array(buf), src.type || '');
            if (!got) return reject(new DOMException('The source image could not be decoded.', 'InvalidStateError'));
            canvas.width = got[0]; canvas.height = got[1];
            const px = new Uint8Array(got[2]);
            N.write(canvas, px, got[0], got[1], 0, 0);
            done(px);
          }, reject);
          return;
        }
        if (src instanceof ImageData) {
          canvas.width = src.width; canvas.height = src.height;
          N.write(canvas, src.data, src.width, src.height, 0, 0);
          return done(new Uint8Array(src.data));
        }
        const straight = src instanceof ImageBitmap ? src._xwebRaw : undefined;
        if (src instanceof ImageBitmap) {
          if (!src._xwebBitmapOf) return reject(new DOMException('The image bitmap is closed.', 'InvalidStateError'));
          src = src._xwebBitmapOf;
        }
        const isVideo = typeof HTMLVideoElement === 'function' && src instanceof HTMLVideoElement;
        const isImage = typeof HTMLImageElement === 'function' && src instanceof HTMLImageElement;
        if (!isVideo && !isImage && !isCanvas(src))
          return reject(new TypeError('createImageBitmap: not an image, video, canvas, Blob or ImageData'));
        const w = isVideo ? src.videoWidth : isImage ? src.naturalWidth : src.width;
        const h = isVideo ? src.videoHeight : isImage ? src.naturalHeight : src.height;
        if (!w || !h) return reject(new DOMException('The source image has no size (not loaded).', 'InvalidStateError'));
        canvas.width = w; canvas.height = h;
        canvas.getContext('2d').drawImage(src, 0, 0);
        done(straight);
      });
    };
    // A canvas's picture as an ImageBitmap of its own.
    const pictureOf = (canvas) => {
      const out = newCanvas(), w = canvas.width, h = canvas.height;
      out.width = w; out.height = h;
      if (w && h) out.getContext('2d').drawImage(canvas, 0, 0);
      return new ImageBitmap(bitmapKey, out);
    };
    const renderers = new WeakMap();
    class ImageBitmapRenderingContext {
      constructor(key, canvas) {
        if (key !== ctxKey) throw new TypeError('Illegal constructor');
        Object.defineProperty(this, 'canvas', { value: canvas, enumerable: true });
      }
      transferFromImageBitmap(bitmap) {
        const c = this.canvas, w = c.width, h = c.height;
        N.reset(c);
        if (bitmap == null) return;
        if (!(bitmap instanceof ImageBitmap)) throw new TypeError("Failed to execute 'transferFromImageBitmap' on 'ImageBitmapRenderingContext': parameter 1 is not of type 'ImageBitmap'.");
        const from = bitmap._xwebBitmapOf;
        if (!from) throw new DOMException('The input ImageBitmap has been detached', 'InvalidStateError');
        N.drawCanvas(c, from, new Float32Array([w / from.width, 0, 0, h / from.height, 0, 0]), 1);
        bitmap.close();
      }
    }

    // OffscreenCanvas: a canvas that isn't in the page, there in workers too. It's a <canvas>
    // underneath, so everything that draws on one draws on it. One a page's canvas gives
    // (transferControlToOffscreen) is that canvas: drawn on here, it's on the page at once;
    // sent to a worker, the worker's is one of its own, whose frames come back to be shown.
    const getAttribute = Element.prototype.getAttribute, setAttribute = Element.prototype.setAttribute;
    const placeholders = new WeakMap();     // a page's canvas: the OffscreenCanvas it gave
    const sizes = new WeakSet(), sentAway = new WeakSet(), givenBy = new WeakMap();
    const isLive = (v) => sizes.has(v) && !sentAway.has(v);
    const mine = (v, what) => {
      if (!sizes.has(v)) throw new TypeError('Illegal invocation');
      if (sentAway.has(v)) throw new DOMException(`Failed to execute '${what}' on 'OffscreenCanvas': Cannot be used after its control was transferred.`, 'InvalidStateError');
    };
    class OffscreenCanvas extends EventTarget {
      constructor(width, height) {
        if (arguments.length < 2) throw new TypeError(`Failed to construct 'OffscreenCanvas': 2 arguments required, but only ${arguments.length} present.`);
        const c = Object.setPrototypeOf(newCanvas(), new.target.prototype);
        sizes.add(c);
        c.width = width;
        c.height = height;
        return c;
      }
      get width() { return sentAway.has(this) ? 0 : parseInt(getAttribute.call(this, 'width'), 10) || 0; }
      set width(v) { resize(this, 'width', v); }
      get height() { return sentAway.has(this) ? 0 : parseInt(getAttribute.call(this, 'height'), 10) || 0; }
      set height(v) { resize(this, 'height', v); }
      getContext(type, attrs) {
        mine(this, 'getContext');
        type = String(type);
        if (!['2d', 'webgl', 'webgl2', 'bitmaprenderer', 'webgpu'].includes(type))
          throw new TypeError(`Failed to execute 'getContext' on 'OffscreenCanvas': The provided value '${type}' is not a valid enum value of type OffscreenRenderingContextType.`);
        const c = P.getContext.call(this, type, attrs);
        if (c && type === '2d' && c instanceof CanvasRenderingContext2D) Object.setPrototypeOf(c, OffscreenCanvasRenderingContext2D.prototype);
        return c;
      }
      convertToBlob(options) {
        try { mine(this, 'convertToBlob'); if (!this.width || !this.height) throw new DOMException('The canvas has no size.', 'IndexSizeError'); }
        catch (e) { return Promise.reject(e); }
        return new Promise((resolve) => resolve(new Blob([readable(N.png(this))], { type: 'image/png' })));
      }
      transferToImageBitmap() {
        mine(this, 'transferToImageBitmap');
        if (!contexts.has(this) && !isGl(this))
          throw new DOMException("Failed to execute 'transferToImageBitmap' on 'OffscreenCanvas': Cannot transfer an ImageBitmap from an OffscreenCanvas with no context", 'InvalidStateError');
        const b = pictureOf(this);
        if (contexts.has(this)) clearAll(contexts.get(this));
        return b;
      }
    }
    // (All of it clear, its state as it was.)
    const clearAll = (x) => { x.save(); x.setTransform(1, 0, 0, 1, 0, 0); x._s.clips = []; x.clearRect(0, 0, x.canvas.width, x.canvas.height); x.restore(); };
    let isGl = () => false;
    const resize = (c, dim, v) => {
      if (!sizes.has(c)) throw new TypeError('Illegal invocation');
      if (sentAway.has(c)) return;
      setAttribute.call(c, dim, String(Math.max(0, v >>> 0)));
      const x = contexts.get(c);
      if (x) { x._s = fresh(); x._stack = []; x._path = new Builder(); }
      N.reset(c);
    };
    class OffscreenCanvasRenderingContext2D extends CanvasRenderingContext2D {}
    for (const k of Reflect.ownKeys(CanvasRenderingContext2D.prototype))
      if (k !== 'constructor' && !Object.hasOwn(OffscreenCanvasRenderingContext2D.prototype, k))
        Object.defineProperty(OffscreenCanvasRenderingContext2D.prototype, k, Object.getOwnPropertyDescriptor(CanvasRenderingContext2D.prototype, k));
    P.transferControlToOffscreen = function transferControlToOffscreen() {
      if (!(this instanceof HTMLCanvasElement)) throw new TypeError('Illegal invocation');
      if (placeholders.has(this) || contexts.has(this) || renderers.has(this) || isGl(this))
        throw new DOMException("Failed to execute 'transferControlToOffscreen' on 'HTMLCanvasElement': Cannot transfer control from a canvas " +
                               (placeholders.has(this) ? 'for more than one time.' : 'that has a rendering context.'), 'InvalidStateError');
      const w = this.width, h = this.height, c = N.twin(this, OffscreenCanvas.prototype);
      sizes.add(c);
      setAttribute.call(c, 'width', String(w));
      setAttribute.call(c, 'height', String(h));
      placeholders.set(this, c);
      givenBy.set(c, this);
      return c;
    };
    // To a worker (or back): the size, and a port its frames come by, if it's a page's.
    offscreen.is = (v) => sizes.has(v);
    offscreen.send = (c) => {
      if (sentAway.has(c)) throw domException('An OffscreenCanvas could not be cloned because it was detached.', 'DataCloneError');
      if (contexts.has(c) || renderers.has(c) || isGl(c)) throw domException('An OffscreenCanvas could not be cloned because it had a rendering context.', 'InvalidStateError');
      const w = c.width, h = c.height;
      let port = commits.get(c) || null;     // (a worker's, sent on)
      const page = givenBy.get(c);
      if (page) {
        const both = new MessageChannel();
        both.port1.onmessage = (e) => {
          const [fw, fh, px] = e.data;
          if (page.width !== fw) setAttribute.call(page, 'width', String(fw));
          if (page.height !== fh) setAttribute.call(page, 'height', String(fh));
          N.reset(page);
          N.write(page, new Uint8Array(px), fw, fh, 0, 0);
          // The next when this one's been shown.
          requestAnimationFrame(() => both.port1.postMessage(0));
        };
        port = both.port2;
      }
      commits.delete(c);
      sentAway.add(c);
      return [w, h, port];
    };
    offscreen.receive = (w, h, port) => {
      const c = new OffscreenCanvas(w, h);
      if (port) {
        commits.set(c, port);
        const link = { c, port, seen: N.version(c), busy: false };
        links.push(link);
        port.onmessage = () => { link.busy = false; commit(); };
      }
      return c;
    };
    const commits = new Map(), links = [];
    const commit = () => {
      for (const l of links) {
        const at = N.version(l.c);
        if (l.busy || at === l.seen || !commits.has(l.c)) continue;
        const f = N.frame(l.c);
        l.seen = at;
        if (!f) continue;
        l.busy = true;
        l.port.postMessage(f, [f[2]]);
      }
    };
    Object.defineProperty(global, '__xwebCommit', { value: commit, configurable: true });
    offscreen.bitmap = (b) => {
      const c = b._xwebBitmapOf, f = c && N.frame(c);
      if (!f) throw domException('An ImageBitmap could not be cloned because it ' + (c ? 'has another site\'s picture.' : 'is detached.'), 'DataCloneError');
      return [f[0], f[1], b._xwebRaw ? b._xwebRaw.slice().buffer : f[2], !!b._xwebNone];
    };
    offscreen.isBitmap = (v) => v instanceof ImageBitmap;
    offscreen.bitmapFrom = (w, h, px, none) => {
      const c = newCanvas();
      c.width = w; c.height = h;
      const bits = new Uint8Array(px);
      N.write(c, bits, w, h, 0, 0);
      const b = new ImageBitmap(bitmapKey, c);
      if (none) { Object.defineProperty(b, '_xwebNone', { value: true, configurable: true }); Object.defineProperty(b, '_xwebRaw', { value: bits, configurable: true }); }
      return b;
    };
    for (const [name, value] of [['OffscreenCanvas', OffscreenCanvas], ['OffscreenCanvasRenderingContext2D', OffscreenCanvasRenderingContext2D],
                                 ['ImageBitmapRenderingContext', ImageBitmapRenderingContext]]) {
      Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });
      Object.defineProperty(value.prototype, Symbol.toStringTag, { value: name, configurable: true });
    }
    Object.defineProperty(global, 'ImageBitmap', { value: ImageBitmap, writable: true, configurable: true, enumerable: false });
    Object.defineProperty(global, 'createImageBitmap', { value: createImageBitmap, writable: true, configurable: true, enumerable: true });
    for (const [name, value] of [['CanvasRenderingContext2D', CanvasRenderingContext2D], ['Path2D', Path2D], ['CanvasGradient', CanvasGradient],
                                 ['CanvasPattern', CanvasPattern], ['ImageData', ImageData]])
      Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });

    // WebGL (script_webgl.cc): each context one of the driver's; the objects a page gets
    // hold the driver's names for what they stand for.
    if (global.__xwebGL) {
      const G = global.__xwebGL;
      delete global.__xwebGL;
      const glKey = {};
      const glContexts = new WeakMap();
      const INVALID_VALUE = 0x501, INVALID_OPERATION = 0x502;
      // Our own fields on what a page gets, which it isn't shown.
      const hide = (o, fields) => {
        for (const k in fields) Object.defineProperty(o, k, { value: fields[k], writable: true, configurable: true, enumerable: false });
      };
      class WebGLObject {
        constructor(key, ctx, name) {
          if (key !== glKey) throw new TypeError('Illegal constructor');
          // (_bound: been bound, which is when it becomes a thing of its kind)
          hide(this, { _ctx: ctx, _name: name, _deleted: false, _gen: ctx._gen, _bound: false, _kind: 0 });
        }
      }
      class WebGLBuffer extends WebGLObject {}
      class WebGLTexture extends WebGLObject {}
      class WebGLFramebuffer extends WebGLObject {}
      class WebGLRenderbuffer extends WebGLObject {}
      class WebGLShader extends WebGLObject {}
      class WebGLProgram extends WebGLObject {
        constructor(key, ctx, name) { super(key, ctx, name); hide(this, { _shaders: new Set(), _link: 0 }); }
      }
      class WebGLVertexArrayObjectOES extends WebGLObject {}
      class WebGLUniformLocation {
        constructor(key, program, loc) {
          if (key !== glKey) throw new TypeError('Illegal constructor');
          hide(this, { _program: program, _loc: loc, _link: program._link });
        }
      }
      class WebGLActiveInfo {
        constructor(key, name, size, type) {
          if (key !== glKey) throw new TypeError('Illegal constructor');
          this.name = name; this.size = size; this.type = type;
        }
      }
      class WebGLShaderPrecisionFormat {
        constructor(key, rangeMin, rangeMax, precision) {
          if (key !== glKey) throw new TypeError('Illegal constructor');
          this.rangeMin = rangeMin; this.rangeMax = rangeMax; this.precision = precision;
        }
      }
      class WebGLContextEvent extends Event {
        constructor(type, init) { super(type, init); this.statusMessage = (init && init.statusMessage) || ''; }
      }
      const bytesOf = v => ArrayBuffer.isView(v) || v instanceof ArrayBuffer;
      const list = v => { if (v == null || typeof v !== 'object') throw new TypeError('not an array'); return v; };
      const f32 = v => v instanceof Float32Array ? v : new Float32Array(list(v));
      const i32 = v => v instanceof Int32Array ? v : new Int32Array(list(v));
      // Native functions of only numbers, the context's first.
      const few = (args, n, name) => { if (args.length < n) throw new TypeError(name + ': ' + n + ' arguments are needed'); };
      const pass = (f, n, name) => {
        switch (n) {
          case 0: return function () { return f(this._id); };
          case 1: return function (a) { few(arguments, 1, name); return f(this._id, a); };
          case 2: return name.startsWith('get') ? function (a, b) { few(arguments, 2, name); return f(this._id, a, b) ?? null; }
                                               : function (a, b) { few(arguments, 2, name); return f(this._id, a, b); };
          case 3: return function (a, b, c) { few(arguments, 3, name); return f(this._id, a, b, c); };
          case 4: return function (a, b, c, d) { few(arguments, 4, name); return f(this._id, a, b, c, d); };
          case 5: return function (a, b, c, d, e) { few(arguments, 5, name); return f(this._id, a, b, c, d, e); };
          default: return function (a, b, c, d, e, g, h, i) { few(arguments, n, name); return f(this._id, a, b, c, d, e, g, h, i); };
        }
      };

      // What WebGL 1 and 2 contexts share (neither is the other's kind, as in browsers).
      class GLContext {
        constructor(key, canvas, id, attrs) {
          if (key !== glKey) throw new TypeError('Illegal constructor');
          // (_names: 'b' + name: the WebGLBuffer, and so on; _gen: counted up as it's lost)
          hide(this, { _canvas: canvas, _id: id, _attrs: attrs, _names: new Map(), _program: null, _ext: new Map(), _flipY: false,
                       _premultiply: false, _lostSaid: false, _gen: 0, _mayRestore: false, _compressed: [] });
        }
        get canvas() { return this._canvas; }
        get drawingBufferWidth() { return G.size(this._id)[0]; }
        get drawingBufferHeight() { return G.size(this._id)[1]; }
        getContextAttributes() { return this.isContextLost() ? null : Object.assign({}, this._attrs); }
        isContextLost() { return G.lost(this._id); }
        getError() {
          if (this.isContextLost()) {
            if (!this._lostSaid) {
              this._lostSaid = true;
              return 0x9242;   // CONTEXT_LOST_WEBGL
            }
            return this._errors && this._errors.shift() || 0;
          }
          return G.getError(this._id);
        }
        _fail(e) { G.error(this._id, e); }
        // An object of ours, to be used (null passes, when it may be).
        _ok(o, Kind, nullable) {
          if (o == null && nullable) return true;
          if (!(o instanceof Kind)) throw new TypeError('not a ' + Kind.name);
          if (o._ctx !== this || o._gen !== this._gen) { this._fail(INVALID_OPERATION); return false; }
          if (o._deleted && !o._held) {
            this._fail(Kind === WebGLProgram || Kind === WebGLShader ? INVALID_VALUE : INVALID_OPERATION);
            return false;
          }
          return true;
        }
        _new(Kind, tag, name) {
          if (!name) return null;
          const o = new Kind(glKey, this, name);
          this._names.set(tag + name, o);
          return o;
        }
        _of(tag, name) { return name ? this._names.get(tag + name) || null : null; }
        _delete(o, Kind, tag, f) {
          if (o == null) return;
          if (!(o instanceof Kind)) throw new TypeError('not a ' + Kind.name);
          if (o._ctx !== this || o._gen !== this._gen) return this._fail(INVALID_OPERATION);
          if (o._deleted) return;
          f(this._id, o._name);
          o._deleted = true;
          // (Its name may still be attached to something, so it's remembered; the driver
          // gives it to another, which takes its place here, once it's not.)
        }
        _is(o, Kind) {
          if (o == null) return false;
          if (!(o instanceof Kind)) throw new TypeError('not a ' + Kind.name);
          return o._ctx === this && o._gen === this._gen && !o._deleted && o._bound && !this.isContextLost();
        }
        // Shaders live while a program has them, a program while it's in use.
        _letGo(s) {
          if (!s._deleted) return;
          for (const p of s._in) return;
          hide(s, { _held: false });
        }

        createBuffer() { return this._new(WebGLBuffer, 'b', G.createBuffer(this._id)); }
        createFramebuffer() { return this._new(WebGLFramebuffer, 'f', G.createFramebuffer(this._id)); }
        createRenderbuffer() { return this._new(WebGLRenderbuffer, 'r', G.createRenderbuffer(this._id)); }
        createTexture() { return this._new(WebGLTexture, 't', G.createTexture(this._id)); }
        createProgram() { return this._new(WebGLProgram, 'p', G.createProgram(this._id)); }
        createShader(type) { return this._new(WebGLShader, 's', G.createShader(this._id, type)); }
        deleteBuffer(o) { this._delete(o, WebGLBuffer, 'b', G.deleteBuffer); }
        deleteFramebuffer(o) { this._delete(o, WebGLFramebuffer, 'f', G.deleteFramebuffer); }
        deleteRenderbuffer(o) { this._delete(o, WebGLRenderbuffer, 'r', G.deleteRenderbuffer); }
        deleteTexture(o) { this._delete(o, WebGLTexture, 't', G.deleteTexture); }
        deleteProgram(o) {
          const was = o != null && o._deleted;
          this._delete(o, WebGLProgram, 'p', G.deleteProgram);
          if (o != null && o._deleted && !was) {
            if (this._program === o) hide(o, { _held: true });
            else this._unshade(o);
          }
        }
        _unshade(p) { for (const s of p._shaders) { s._in.delete(p); this._letGo(s); } }
        deleteShader(o) {
          const was = o != null && o._deleted;
          this._delete(o, WebGLShader, 's', G.deleteShader);
          if (o != null && o._deleted && !was && o._in && o._in.size) hide(o, { _held: true });
        }
        isBuffer(o) { return this._is(o, WebGLBuffer); }
        isFramebuffer(o) { return this._is(o, WebGLFramebuffer); }
        isRenderbuffer(o) { return this._is(o, WebGLRenderbuffer); }
        isTexture(o) { return this._is(o, WebGLTexture); }
        isProgram(o) { if (o) hide(o, { _bound: true }); return this._is(o, WebGLProgram) || !!(o && o._held && o._ctx === this); }
        isShader(o) { if (o) hide(o, { _bound: true }); return this._is(o, WebGLShader) || !!(o && o._held && o._ctx === this); }
        bindBuffer(t, o) {
          if (!this._ok(o, WebGLBuffer, true) || !this._kindOk(t, o)) return;
          G.bindBuffer(this._id, t, o ? o._name : 0);
        }
        // A buffer is for elements, or for anything else, from the first it's bound as.
        _kindOk(t, o) {
          if (!o) return true;
          if (!(t === 0x8892 || t === 0x8893 || (this._webgl2 && (t === 0x8F36 || t === 0x8F37 || t === 0x88EB || t === 0x88EC || t === 0x8C8E || t === 0x8A11)))) {
            this._fail(0x500);
            return false;
          }
          const kind = t === 0x8893 ? 2 : (t === 0x8F36 || t === 0x8F37) && o._kind ? 0 : 1;   // (one for elements may be copied, too)
          if (kind && o._kind && kind !== o._kind) { this._fail(INVALID_OPERATION); return false; }
          o._kind = o._kind || kind;
          o._bound = true;
          return true;
        }
        bindFramebuffer(t, o) { if (!this._ok(o, WebGLFramebuffer, true)) return;
          if (!(t === 0x8D40 || (this._webgl2 && (t === 0x8CA8 || t === 0x8CA9)))) return this._fail(0x500);
          if (o) o._bound = true;
          G.bindFramebuffer(this._id, t, o ? o._name : 0); }
        bindRenderbuffer(t, o) { if (!this._ok(o, WebGLRenderbuffer, true)) return;
          if (o && t === 0x8D41) o._bound = true;
          G.bindRenderbuffer(this._id, t, o ? o._name : 0); }
        bindTexture(t, o) { if (!this._ok(o, WebGLTexture, true)) return;
          if (!(t === 0x0DE1 || t === 0x8513 || (this._webgl2 && (t === 0x806F || t === 0x8C1A)))) return this._fail(0x500);
          // (A texture is of the target it's first bound to.)
          if (o && o._kind && o._kind !== t) return this._fail(INVALID_OPERATION);
          if (o) { o._bound = true; o._kind = t; }
          G.bindTexture(this._id, t, o ? o._name : 0); }
        framebufferRenderbuffer(t, att, rt, o) {
          if (!this._ok(o, WebGLRenderbuffer, true)) return;
          if (o && !o._bound) return this._fail(INVALID_OPERATION);
          G.framebufferRenderbuffer(this._id, t, att, rt, o ? o._name : 0);
        }
        framebufferTexture2D(t, att, tt, o, level) {
          if (!this._ok(o, WebGLTexture, true)) return;
          if (o && !o._bound) return this._fail(INVALID_OPERATION);
          G.framebufferTexture2D(this._id, t, att, tt, o ? o._name : 0, level);
        }
        getFramebufferAttachmentParameter(t, att, p) {
          const v = G.getFramebufferAttachmentParameter(this._id, t, att, p);
          if (p === 0x8CD1) {   // FRAMEBUFFER_ATTACHMENT_OBJECT_NAME: the object
            const type = G.getFramebufferAttachmentParameter(this._id, t, att, 0x8CD0);
            return type === 0x8D41 ? this._of('r', v) : type === 0x1702 ? this._of('t', v) : null;
          }
          return v === undefined ? null : v;
        }

        // Shaders and programs.
        shaderSource(s, source) {
          if (!this._ok(s, WebGLShader)) return;
          hide(s, { _source: String(source) });
        }
        getShaderSource(s) { return this._ok(s, WebGLShader) ? (s._source ?? '') : null; }
        compileShader(s) { if (this._ok(s, WebGLShader)) G.compileShader(this._id, s._name, s._source || ''); }
        getShaderParameter(s, p) {
          if (!this._ok(s, WebGLShader)) return null;
          if (p === 0x91B1 && this._ext.has('khr_parallel_shader_compile')) return true;   // COMPLETION_STATUS_KHR: compiled as it was asked
          if (p === 0x8B80 && s._deleted) return true;   // DELETE_STATUS
          const v = G.getShaderParameter(this._id, s._name, p);
          return p === 0x8B4F || v == null ? v ?? null : !!v;   // SHADER_TYPE a number; the rest yes or no
        }
        getShaderInfoLog(s) { return this._ok(s, WebGLShader) ? G.getShaderInfoLog(this._id, s._name) : null; }
        getShaderPrecisionFormat(st, pt) {
          const v = G.getShaderPrecisionFormat(this._id, st, pt);
          return v && v[0] !== undefined ? new WebGLShaderPrecisionFormat(glKey, v[0], v[1], v[2]) : null;
        }
        attachShader(p, s) {
          if (!this._ok(p, WebGLProgram) || !this._ok(s, WebGLShader)) return;
          // (One of a kind: the driver may take a second.)
          const type = s._type || (hide(s, { _type: G.getShaderParameter(this._id, s._name, 0x8B4F) }), s._type);
          for (const other of p._shaders) if (other._type === type) return this._fail(INVALID_OPERATION);
          G.attachShader(this._id, p._name, s._name);
          p._shaders.add(s);
          if (!s._in) hide(s, { _in: new Set() });
          s._in.add(p);
        }
        detachShader(p, s) {
          if (!this._ok(p, WebGLProgram) || !this._ok(s, WebGLShader)) return;
          G.detachShader(this._id, p._name, s._name);
          p._shaders.delete(s);
          if (s._in) { s._in.delete(p); this._letGo(s); }
        }
        getAttachedShaders(p) { return this._ok(p, WebGLProgram) ? [...p._shaders] : null; }
        linkProgram(p) {
          if (!this._ok(p, WebGLProgram)) return;
          G.linkProgram(this._id, p._name);
          p._link++;
        }
        useProgram(p) {
          if (!this._ok(p, WebGLProgram, true)) return;
          if (!G.useProgram(this._id, p ? p._name : 0)) return;
          const was = this._program;
          this._program = p || null;
          if (was && was !== p && was._held) { hide(was, { _held: false }); this._unshade(was); }
        }
        validateProgram(p) { if (this._ok(p, WebGLProgram)) G.validateProgram(this._id, p._name); }
        getProgramParameter(p, pname) {
          if (!this._ok(p, WebGLProgram)) return null;
          if (pname === 0x91B1 && this._ext.has('khr_parallel_shader_compile')) return true;   // COMPLETION_STATUS_KHR
          if (pname === 0x8B80 && p._deleted) return true;   // DELETE_STATUS
          const v = G.getProgramParameter(this._id, p._name, pname);
          if (v == null) return null;
          // DELETE_STATUS, LINK_STATUS, VALIDATE_STATUS: yes or no; the rest numbers.
          return pname === 0x8B80 || pname === 0x8B82 || pname === 0x8B83 ? !!v : v;
        }
        getProgramInfoLog(p) { return this._ok(p, WebGLProgram) ? G.getProgramInfoLog(this._id, p._name) : null; }
        bindAttribLocation(p, i, name) { if (this._ok(p, WebGLProgram)) G.bindAttribLocation(this._id, p._name, i, String(name)); }
        getAttribLocation(p, name) { return this._ok(p, WebGLProgram) ? G.getAttribLocation(this._id, p._name, String(name)) : -1; }
        getUniformLocation(p, name) {
          if (!this._ok(p, WebGLProgram)) return null;
          const loc = G.getUniformLocation(this._id, p._name, String(name));
          return loc >= 0 ? new WebGLUniformLocation(glKey, p, loc) : null;
        }
        _active(p, i, uniform) {
          if (!this._ok(p, WebGLProgram)) return null;
          const v = G.getActive(this._id, p._name, i, uniform ? 1 : 0);
          return v ? new WebGLActiveInfo(glKey, v[0], v[1], v[2]) : null;
        }
        getActiveAttrib(p, i) { return this._active(p, i, false); }
        getActiveUniform(p, i) { return this._active(p, i, true); }
        getUniform(p, l) {
          if (!(l instanceof WebGLUniformLocation)) throw new TypeError('not a WebGLUniformLocation');
          if (!this._ok(p, WebGLProgram)) return null;
          if (l._program !== p || l._link !== p._link) { this._fail(INVALID_OPERATION); return null; }
          const v = G.getUniform(this._id, p._name, l._loc);
          if (!v) return null;
          const type = v.pop();
          switch (type) {
            case 0x1406: case 0x1404: case 0x1405: case 0x8B5E: case 0x8B60: case 0x8B5F: case 0x8B62: case 0x8DC1: return v[0];
            case 0x8B56: return !!v[0];
            case 0x8B57: case 0x8B58: case 0x8B59: return v.map(Boolean);
            case 0x8B53: case 0x8B54: case 0x8B55: return new Int32Array(v);
            case 0x8DC6: case 0x8DC7: case 0x8DC8: return new Uint32Array(v);
            default: return new Float32Array(v);
          }
        }
        _loc(l) {
          if (l == null) return false;
          if (!(l instanceof WebGLUniformLocation)) throw new TypeError('not a WebGLUniformLocation');
          if (l._program !== this._program || l._link !== l._program._link) { this._fail(INVALID_OPERATION); return false; }
          return true;
        }
        uniformMatrix2fv(l, t, v) { this._matrix(l, 22, t, v); }
        uniformMatrix3fv(l, t, v) { this._matrix(l, 33, t, v); }
        uniformMatrix4fv(l, t, v) { this._matrix(l, 44, t, v); }
        _matrix(l, n, transpose, v) {
          if (!this._loc(l)) return;
          if (transpose && !this._webgl2) return this._fail(INVALID_VALUE);
          G.uniformMatrix(this._id, l._loc, n, transpose ? 1 : 0, f32(v));
        }

        // Attributes.
        vertexAttrib1f(i, x) { if (this._attribKinds) this._attribKinds[i] = null; G.vertexAttrib4f(this._id, i, x, 0, 0, 1); }
        vertexAttrib2f(i, x, y) { if (this._attribKinds) this._attribKinds[i] = null; G.vertexAttrib4f(this._id, i, x, y, 0, 1); }
        vertexAttrib3f(i, x, y, z) { if (this._attribKinds) this._attribKinds[i] = null; G.vertexAttrib4f(this._id, i, x, y, z, 1); }
        vertexAttrib4f(i, x, y, z, w) { if (this._attribKinds) this._attribKinds[i] = null; G.vertexAttrib4f(this._id, i, x, y, z, w); }
        vertexAttrib1fv(i, v) { if (this._attribKinds) this._attribKinds[i] = null; G.vertexAttribv(this._id, i, 1, f32(v)); }
        vertexAttrib2fv(i, v) { if (this._attribKinds) this._attribKinds[i] = null; G.vertexAttribv(this._id, i, 2, f32(v)); }
        vertexAttrib3fv(i, v) { if (this._attribKinds) this._attribKinds[i] = null; G.vertexAttribv(this._id, i, 3, f32(v)); }
        vertexAttrib4fv(i, v) { if (this._attribKinds) this._attribKinds[i] = null; G.vertexAttribv(this._id, i, 4, f32(v)); }
        getVertexAttrib(i, p) {
          const whole = this._attribKinds && this._attribKinds[i];
          const v = G.getVertexAttrib(this._id, i, p, whole === Int32Array ? 1 : whole ? 2 : 0);
          if (v == null) return null;
          // CURRENT_VERTEX_ATTRIB (of the kind it was last set as)
          if (p === 0x8626) {
            const kind = this._attribKinds && this._attribKinds[i];
            return kind ? new kind(v) : new Float32Array(v);
          }
          if (p === 0x889F) return this._of('b', v);                   // VERTEX_ATTRIB_ARRAY_BUFFER_BINDING
          if (p === 0x8622 || p === 0x886A || p === 0x88FD) return !!v;   // ENABLED, NORMALIZED, INTEGER
          return v === undefined ? null : v;
        }
        getVertexAttribOffset(i, p) {
          if (p !== 0x8645) { this._fail(0x500); return 0; }
          return G.getVertexAttrib(this._id, i, p) || 0;
        }

        vertexAttribPointer(i, size, type, normalized, stride, offset) {
          few(arguments, 6, 'vertexAttribPointer');
          G.vertexAttribPointer(this._id, i, size, type, !!normalized, stride, offset);
        }
        checkFramebufferStatus(t) {
          few(arguments, 1, 'checkFramebufferStatus');
          return this.isContextLost() ? 0x8CDD : G.checkFramebufferStatus(this._id, t);   // FRAMEBUFFER_UNSUPPORTED
        }
        // (Booleans, whatever the page gives for them.)
        depthMask(on) { G.depthMask(this._id, !!on); }
        colorMask(r, g, b, a) { G.colorMask(this._id, !!r, !!g, !!b, !!a); }
        sampleCoverage(v, invert) { G.sampleCoverage(this._id, v, !!invert); }
        blendEquation(e) { G.blendEquationSeparate(this._id, e, e); }
        blendFunc(s, d) { G.blendFuncSeparate(this._id, s, d, s, d); }
        stencilFunc(f, ref, mask) { G.stencilFuncSeparate(this._id, 0x408, f, ref, mask); }
        stencilMask(mask) { G.stencilMaskSeparate(this._id, 0x408, mask); }

        // Drawing.
        drawArrays(mode, first, count) { G.drawArrays(this._id, mode, first, count); }
        drawElements(mode, count, type, offset) { G.drawElements(this._id, mode, count, type, offset); }
        _drawArraysInstanced(mode, first, count, n) { G.drawArrays(this._id, mode, first, count, n); }
        _drawElementsInstanced(mode, count, type, offset, n) { G.drawElements(this._id, mode, count, type, offset, n); }

        // Buffers.
        bufferData(t, data, usage) {
          if (data === null) return this._fail(INVALID_VALUE);
          G.bufferData(this._id, t, bytesOf(data) ? data : Number(data), usage);
        }
        bufferSubData(t, offset, data) {
          if (data == null) return this._fail(INVALID_VALUE);
          G.bufferSubData(this._id, t, offset, data);
        }

        // Textures and pixels.
        pixelStorei(p, v) {
          if (p === 0x9240) this._flipY = !!v;
          else if (p === 0x9241) this._premultiply = !!v;
          else if (p === 0x9243) {
            if (v !== 0 && v !== 0x9244) return this._fail(INVALID_VALUE);
            hide(this, { _colorspace: v });
          }
          G.pixelStorei(this._id, p, typeof v === 'boolean' ? +v : v);
        }
        texImage2D(target, level, internalformat, a, b, c, d, e, f) {
          if (arguments.length === 6) return this._texSource(0, target, level, internalformat, 0, 0, a, b, c);
          if (f != null && !ArrayBuffer.isView(f)) throw new TypeError('texImage2D: pixels must be an ArrayBufferView');
          G.texImage2D(this._id, target, level, internalformat, a, b, c, d, e, f ?? null);
        }
        texSubImage2D(target, level, x, y, a, b, c, d, e) {
          if (arguments.length === 7) return this._texSource(1, target, level, 0, x, y, a, b, c);
          if (e == null) return this._fail(INVALID_VALUE);
          if (!ArrayBuffer.isView(e)) throw new TypeError('texSubImage2D: pixels must be an ArrayBufferView');
          G.texSubImage2D(this._id, target, level, x, y, a, b, c, d, e);
        }
        _texSource(sub, target, level, internalformat, x, y, format, type, src, part) {
          // (part, WebGL 2's: which layer it's put at, and the size of what's taken of it)
          const put = part ? (kind, a, b, c) => G.texSource(this._id, sub, target, level, internalformat, x, y, format, type, kind, a, b, c, ...part)
                           : (kind, a, b, c) => G.texSource(this._id, sub, target, level, internalformat, x, y, format, type, kind, a, b, c);
          const send = (kind, a, b, c) => {
            if (put(kind, a, b, c) === null) throw new DOMException('The image is cross-origin, and its server does not let the page read it.', 'SecurityError');
          };
          if (src == null) throw new TypeError('no source for the texture');
          if (isCanvas(src._xwebBitmapOf)) {
            const flip = this._flipY, premultiply = this._premultiply, raw = src._xwebRaw;
            if (flip) G.pixelStorei(this._id, 0x9240, 0);
            const straight = !!(raw || src._xwebNone);
            if (premultiply === straight) G.pixelStorei(this._id, 0x9241, +!straight);
            try {
              if (raw) send(2, raw, src.width, src.height);
              else send(1, src._xwebBitmapOf, 0, 0);
            } finally {
              if (flip) G.pixelStorei(this._id, 0x9240, 1);
              if (premultiply === straight) G.pixelStorei(this._id, 0x9241, +premultiply);
            }
            return;
          }
          if (typeof HTMLImageElement === 'function' && src instanceof HTMLImageElement) {
            const url = src.currentSrc || src.src;
            if (url) send(0, url, 0, 0);
            return;
          }
          if (isCanvas(src)) return send(1, src, 0, 0);
          if (src instanceof ImageData || (src.data instanceof Uint8ClampedArray && src.width >= 0))
            return send(2, src.data, src.width, src.height);
          if (typeof HTMLVideoElement === 'function' && src instanceof HTMLVideoElement)
            return send(0, N.videoKey(src), 0, 0);
          throw new TypeError('texImage2D: not an image, canvas or ImageData');
        }
        compressedTexImage2D(target, level, internalformat, w, h, border, data) {
          few(arguments, 7, 'compressedTexImage2D');
          if (data !== undefined && typeof data !== 'number' && !ArrayBuffer.isView(data)) throw new TypeError('compressedTexImage2D: not an ArrayBufferView');
          G.compressedTexImage2D(this._id, target, level, internalformat, w, h, border, data);
        }
        compressedTexSubImage2D(target, level, x, y, w, h, format, data) {
          few(arguments, 8, 'compressedTexSubImage2D');
          if (data !== undefined && typeof data !== 'number' && !ArrayBuffer.isView(data)) throw new TypeError('compressedTexSubImage2D: not an ArrayBufferView');
          G.compressedTexSubImage2D(this._id, target, level, x, y, w, h, format, data);
        }
        readPixels(x, y, w, h, format, type, pixels) {
          if (pixels == null) return this._fail(INVALID_VALUE);
          G.readPixels(this._id, x, y, w, h, format, type, pixels);
        }

        getParameter(p) {
          switch (p) {
            case 0x1F00: return 'WebKit';                                  // VENDOR
            case 0x1F01: return 'WebKit WebGL';                            // RENDERER
            case 0x1F02: return this._webgl2 ? 'WebGL 2.0 (OpenGL ES 3.0 xweb)' : 'WebGL 1.0 (OpenGL ES 2.0 xweb)';
            case 0x8B8C: return this._webgl2 ? 'WebGL GLSL ES 3.00 (OpenGL ES GLSL ES 3.0 xweb)' : 'WebGL GLSL ES 1.0 (OpenGL ES GLSL ES 1.0 xweb)';
            case 0x9240: return this._flipY;
            case 0x9241: return this._premultiply;
            case 0x9243: return this._colorspace ?? 0x9244;                // BROWSER_DEFAULT_WEBGL
            case 0x8B8D: return this._program;                             // CURRENT_PROGRAM
            case 0x935C: case 0x935D: case 0x8E1B: break;
            case 0x8894: case 0x8895: return this._of('b', G.getParameter(this._id, p));   // ARRAY_/ELEMENT_ARRAY_BUFFER_BINDING
            case 0x8CA6: case 0x8CAA: return this._of('f', G.getParameter(this._id, p));   // (DRAW_/READ_)FRAMEBUFFER_BINDING
            case 0x8CA7: return this._of('r', G.getParameter(this._id, p));                // RENDERBUFFER_BINDING
            case 0x8069: case 0x8514: return this._of('t', G.getParameter(this._id, p));   // TEXTURE_BINDING_2D, _CUBE_MAP
            case 0x85B5: return this._of('v', G.getParameter(this._id, p) || 0);           // VERTEX_ARRAY_BINDING
            case 0x8A28: case 0x8F36: case 0x8F37: case 0x88ED: case 0x88EF: case 0x8C8F:     // (WebGL 2's buffer bindings)
              return this._webgl2 ? this._of('b', G.getParameter(this._id, p)) : (this._fail(0x500), null);
            case 0x806A: case 0x8C1D:                                      // TEXTURE_BINDING_3D, _2D_ARRAY
              return this._webgl2 ? this._of('t', G.getParameter(this._id, p)) : (this._fail(0x500), null);
            case 0x8919: return this._webgl2 ? this._of('m', G.getParameter(this._id, p)) : (this._fail(0x500), null);   // SAMPLER_BINDING
            case 0x8E25: return this._webgl2 ? this._of('x', G.getParameter(this._id, p)) : (this._fail(0x500), null);   // TRANSFORM_FEEDBACK_BINDING
            case 0x9247: return 0;                                         // MAX_CLIENT_WAIT_TIMEOUT_WEBGL
            case 0x86A3: return new Uint32Array(this._compressed || []);                    // COMPRESSED_TEXTURE_FORMATS
            case 0x9245: case 0x9246:                                      // UNMASKED_VENDOR_WEBGL, _RENDERER_WEBGL
              if (!this._ext.has('webgl_debug_renderer_info')) { this._fail(0x500); return null; }
              break;
          }
          const v = G.getParameter(this._id, p);
          if (Array.isArray(v)) {
            if (typeof v[0] === 'boolean') return v;
            return p === 0x0D3A || p === 0x0C10 || p === 0x0BA2 ? new Int32Array(v) : new Float32Array(v);
          }
          return v === undefined ? null : v;
        }

        // Lost: told to the page, which says (preventDefault) whether it'd have it back.
        _lose() {
          this._lostSaid = false;
          this._mayRestore = false;
          this._gen++;
          this._names.clear();
          this._program = null;
          setTimeout(() => {
            const e = new WebGLContextEvent('webglcontextlost', { cancelable: true });
            this._canvas.dispatchEvent(e);
            this._mayRestore = e.defaultPrevented;
          }, 0);
        }
        _restore() {
          if (!this.isContextLost() || !this._mayRestore || !G.restore(this._id)) return;
          hide(this, { _ext: this._extKept(), _flipY: false, _premultiply: false, _lostSaid: false, _mayRestore: false, _compressed: [], _errors: null });
          this._canvas.dispatchEvent(new WebGLContextEvent('webglcontextrestored'));
        }
        // (WEBGL_lose_context goes on working, as what brought it back; the rest are asked
        // for again.)
        _extKept() {
          const kept = new Map(), e = this._ext.get('webgl_lose_context');
          if (e) kept.set('webgl_lose_context', e);
          return kept;
        }
        // An error while it's lost (the driver keeps the others).
        _loseError(e) {
          if (this.isContextLost()) hide(this, { _errors: (this._errors || []).concat(e) });
          else this._fail(e);
        }

        // Extensions: each the driver can back, by the name a page asks for (any case).
        getSupportedExtensions() {
          if (this.isContextLost()) return null;
          const table = this._webgl2 ? extensions2 : extensions;
          return Object.keys(table).filter(name => table[name].has(this));
        }
        getExtension(name) {
          name = String(name);
          const key = name.toLowerCase();
          if (this._ext.has(key)) return this._ext.get(key);
          const table = this._webgl2 ? extensions2 : extensions;
          const real = Object.keys(table).find(n => n.toLowerCase() === key);
          if (!real || !table[real].has(this) || this.isContextLost()) return null;
          const ext = table[real].make(this);
          this._ext.set(key, ext);
          G.enableExtension(this._id, real);
          // (Float textures may be drawn to, as they could before there was a way to say so.)
          if (real === 'OES_texture_float' && extensions.WEBGL_color_buffer_float.has(this)) G.enableExtension(this._id, 'WEBGL_color_buffer_float');
          if (real === 'OES_texture_half_float' && extensions.EXT_color_buffer_half_float.has(this)) G.enableExtension(this._id, 'EXT_color_buffer_half_float');
          return ext;
        }
      }
      class WebGLRenderingContext { constructor() { throw new TypeError('Illegal constructor'); } }
      const proto = GLContext.prototype;
      for (const [name, n] of [['activeTexture', 1], ['blendColor', 4], ['blendEquationSeparate', 2],
                               ['blendFuncSeparate', 4], ['clear', 1], ['clearColor', 4], ['clearDepth', 1], ['clearStencil', 1],
                               ['cullFace', 1], ['depthFunc', 1], ['depthRange', 2], ['disable', 1], ['enable', 1],
                               ['disableVertexAttribArray', 1], ['enableVertexAttribArray', 1], ['finish', 0], ['flush', 0], ['frontFace', 1],
                               ['generateMipmap', 1], ['hint', 2], ['lineWidth', 1], ['polygonOffset', 2], ['renderbufferStorage', 4],
                               ['scissor', 4], ['stencilFuncSeparate', 4],
                               ['stencilMaskSeparate', 2], ['stencilOp', 3], ['stencilOpSeparate', 4], ['texParameterf', 3], ['texParameteri', 3],
                               ['viewport', 4], ['copyTexImage2D', 8], ['copyTexSubImage2D', 8],
                               ['getBufferParameter', 2], ['getRenderbufferParameter', 2], ['getTexParameter', 2]])
        Object.defineProperty(proto, name, { value: pass(G[name], n, name), writable: true, configurable: true, enumerable: true });
      Object.defineProperty(proto, 'isEnabled', { value: function isEnabled(cap) { return G.isEnabled(this._id, cap) === true; },
                                                  writable: true, configurable: true, enumerable: true });
      for (const t of ['f', 'i']) {
        for (let n = 1; n <= 4; n++) {
          const f = G['uniform' + n + t];
          const set = n === 1 ? function (l, x) { if (this._loc(l)) f(this._id, l._loc, x); }
                    : n === 2 ? function (l, x, y) { if (this._loc(l)) f(this._id, l._loc, x, y); }
                    : n === 3 ? function (l, x, y, z) { if (this._loc(l)) f(this._id, l._loc, x, y, z); }
                    : function (l, x, y, z, w) { if (this._loc(l)) f(this._id, l._loc, x, y, z, w); };
          const kind = t === 'f' ? n : 10 + n, arr = t === 'f' ? f32 : i32;
          Object.defineProperty(proto, 'uniform' + n + t, { value: set, writable: true, configurable: true, enumerable: true });
          Object.defineProperty(proto, 'uniform' + n + t + 'v', {
            value: function (l, v) { if (this._loc(l)) G.uniformv(this._id, l._loc, kind, arr(v)); },
            writable: true, configurable: true, enumerable: true });
        }
      }
      G.constants(WebGLRenderingContext.prototype);
      G.constants(WebGLRenderingContext);

      // WebGL 2: OpenGL ES 3.0's, which the driver's context already is.
      class WebGLQuery extends WebGLObject {}
      class WebGLSampler extends WebGLObject {}
      class WebGLTransformFeedback extends WebGLObject {}
      class WebGLVertexArrayObject extends WebGLObject {}
      class WebGLSync extends WebGLObject {}
      const u32 = v => v instanceof Uint32Array ? v : new Uint32Array(list(v));
      const within = (v, o, n) => { o = o >>> 0; n = n >>> 0; return o <= v.length && o + n <= v.length; };
      // A view's elements from srcOffset, srcLength of them (0: the rest), as a view.
      const part = (v, srcOffset, srcLength) => {
        if (!srcOffset && !srcLength) return v;
        const n = srcLength || (v.length - (srcOffset | 0));
        return v.subarray(srcOffset | 0, (srcOffset | 0) + n);
      };
      class WebGL2RenderingContext extends GLContext {   // (made one of its own below)
        get _webgl2() { return true; }
        // Buffers, with WebGL 2's offsets into the data.
        bufferData(t, data, usage, srcOffset, length) {
          if (data == null) return this._fail(INVALID_VALUE);
          if (!bytesOf(data)) return G.bufferData(this._id, t, Number(data), usage);
          if (srcOffset !== undefined && ArrayBuffer.isView(data)) {
            if (!within(data, srcOffset, length)) return this._fail(INVALID_VALUE);
            data = part(data, srcOffset, length);
          }
          G.bufferData(this._id, t, data, usage);
        }
        bufferSubData(t, offset, data, srcOffset, length) {
          if (data == null) return this._fail(INVALID_VALUE);
          if (srcOffset !== undefined && ArrayBuffer.isView(data)) {
            if (!within(data, srcOffset, length)) return this._fail(INVALID_VALUE);
            data = part(data, srcOffset, length);
          }
          G.bufferSubData(this._id, t, offset, data);
        }
        copyBufferSubData(rt, wt, ro, wo, size) {
          // (Not between one for elements and one that isn't.)
          const kind = t => {
            const p = { 0x8892: 0x8894, 0x8893: 0x8895, 0x8F36: 0x8F36, 0x8F37: 0x8F37, 0x88EB: 0x88ED, 0x88EC: 0x88EF, 0x8C8E: 0x8C8F, 0x8A11: 0x8A28 }[t];
            const o = p && this._of('b', G.getParameter(this._id, p));
            return o ? o._kind : 0;
          };
          const from = kind(rt), to = kind(wt);
          if (from && to && from !== to) return this._fail(INVALID_OPERATION);
          G.copyBufferSubData(this._id, rt, wt, ro, wo, size);
        }
        getBufferSubData(t, offset, dst, dstOffset, length) {
          if (!ArrayBuffer.isView(dst)) throw new TypeError('getBufferSubData needs an ArrayBufferView');
          if (!within(dst, dstOffset, length)) return this._fail(INVALID_VALUE);
          G.getBufferSubData(this._id, t, offset, part(dst, dstOffset, length));
        }
        bindBufferBase(t, i, o) { if (this._ok(o, WebGLBuffer, true) && this._kindOk(t, o)) G.bindBufferBase(this._id, t, i, o ? o._name : 0); }
        bindBufferRange(t, i, o, offset, size) { if (this._ok(o, WebGLBuffer, true) && this._kindOk(t, o)) G.bindBufferRange(this._id, t, i, o ? o._name : 0, offset, size); }
        getIndexedParameter(t, i) {
          const v = G.getIndexedParameter(this._id, t, i);
          return t === 0x8C8F || t === 0x8A28 ? this._of('b', v) : v;   // TRANSFORM_FEEDBACK_/UNIFORM_BUFFER_BINDING
        }

        // Framebuffers.
        blitFramebuffer(...a) { G.blitFramebuffer(this._id, ...a); }
        framebufferTextureLayer(t, att, o, level, layer) {
          if (this._ok(o, WebGLTexture, true)) G.framebufferTextureLayer(this._id, t, att, o ? o._name : 0, level, layer);
        }
        invalidateFramebuffer() {}
        invalidateSubFramebuffer() {}
        readBuffer(src) { G.readBuffer(this._id, src); }
        renderbufferStorageMultisample(t, samples, format, w, h) { G.renderbufferStorageMultisample(this._id, t, samples, format, w, h); }
        getInternalformatParameter(t, format, p) {
          if (p !== 0x80A9) { this._fail(0x500); return null; }   // SAMPLES only
          return new Int32Array(G.getInternalformatSamples(this._id, t, format));
        }
        drawBuffers(list) { G.drawBuffers(this._id, u32(list)); }
        clearBufferfv(b, i, v, o) { G.clearBuffer(this._id, 0, b, i, part(f32(v), o)); }
        clearBufferiv(b, i, v, o) { G.clearBuffer(this._id, 1, b, i, part(i32(v), o)); }
        clearBufferuiv(b, i, v, o) { G.clearBuffer(this._id, 2, b, i, part(u32(v), o)); }
        clearBufferfi(b, i, depth, stencil) { G.clearBufferfi(this._id, b, i, depth, stencil); }

        // Textures: WebGL 1's forms, and WebGL 2's (a size with a source; an offset into a
        // pixel unpack buffer; an offset into the array).
        texImage2D(target, level, internalformat, a, b, c, d, e, f, g) {
          if (arguments.length === 6) return this._texSource(0, target, level, internalformat, 0, 0, a, b, c);
          if (typeof f === 'number') return G.texImageOffset(this._id, 0, target, level, internalformat, a, b, 1, c, d, e, f);
          if (f != null && !ArrayBuffer.isView(f)) return this._texSource(0, target, level, internalformat, 0, 0, d, e, f, [0, a, b, 1]);
          G.texImage2D(this._id, target, level, internalformat, a, b, c, d, e, f ? part(f, g) : null);
        }
        texSubImage2D(target, level, x, y, a, b, c, d, e, f) {
          if (arguments.length === 7) return this._texSource(1, target, level, 0, x, y, a, b, c);
          if (typeof e === 'number') return G.texImageOffset(this._id, 1, target, level, 0, a, b, 1, 0, c, d, e, x, y, 0);
          if (e == null) return this._fail(INVALID_VALUE);
          if (!ArrayBuffer.isView(e)) return this._texSource(1, target, level, 0, x, y, c, d, e, [0, a, b, 1]);
          G.texSubImage2D(this._id, target, level, x, y, a, b, c, d, part(e, f));
        }
        texImage3D(target, level, internalformat, w, h, depth, border, format, type, src, srcOffset) {
          if (typeof src === 'number') return G.texImageOffset(this._id, 0, target, level, internalformat, w, h, depth, border, format, type, src);
          if (src != null && !ArrayBuffer.isView(src)) return this._texSource(0, target, level, internalformat, 0, 0, format, type, src, [0, w, h, depth]);
          G.texImage3D(this._id, 0, target, level, internalformat, 0, 0, 0, w, h, depth, border, format, type, src ? part(src, srcOffset) : null);
        }
        texSubImage3D(target, level, x, y, z, w, h, depth, format, type, src, srcOffset) {
          if (typeof src === 'number') return G.texImageOffset(this._id, 1, target, level, 0, w, h, depth, 0, format, type, src, x, y, z);
          if (src == null) return this._fail(INVALID_VALUE);
          if (!ArrayBuffer.isView(src)) return this._texSource(1, target, level, 0, x, y, format, type, src, [z, w, h, depth]);
          G.texImage3D(this._id, 1, target, level, 0, x, y, z, w, h, depth, 0, format, type, part(src, srcOffset));
        }
        texStorage2D(t, levels, format, w, h) { G.texStorage2D(this._id, t, levels, format, w, h); }
        texStorage3D(t, levels, format, w, h, d) { G.texStorage3D(this._id, t, levels, format, w, h, d); }
        copyTexSubImage3D(...a) { G.copyTexSubImage3D(this._id, ...a); }
        compressedTexImage2D(t, level, format, w, h, border, data, o, n) {
          few(arguments, 7, 'compressedTexImage2D');
          if (typeof data !== 'number' && !ArrayBuffer.isView(data)) throw new TypeError('compressedTexImage2D: not an ArrayBufferView');
          if (o !== undefined && typeof data !== 'number') {
            if (!within(data, o, n)) return this._fail(INVALID_VALUE);
            data = part(data, o, n);
          }
          G.compressedTexImage2D(this._id, t, level, format, w, h, border, data, +o || 0);
        }
        compressedTexSubImage2D(t, level, x, y, w, h, format, data, o, n) {
          few(arguments, 8, 'compressedTexSubImage2D');
          if (typeof data !== 'number' && !ArrayBuffer.isView(data)) throw new TypeError('compressedTexSubImage2D: not an ArrayBufferView');
          if (o !== undefined && typeof data !== 'number') {
            if (!within(data, o, n)) return this._fail(INVALID_VALUE);
            data = part(data, o, n);
          }
          G.compressedTexSubImage2D(this._id, t, level, x, y, w, h, format, data, +o || 0);
        }
        compressedTexImage3D(t, level, format, w, h, d, border, data, o, n) {
          if (ArrayBuffer.isView(data) && !within(data, o, n)) return this._fail(INVALID_VALUE);
          G.compressedTexImage3D(this._id, t, level, format, w, h, d, border, ...(typeof data === 'number' ? [data, +o || 0] : [part(data, o, n)]));
        }
        compressedTexSubImage3D(t, level, x, y, z, w, h, d, format, data, o, n) {
          if (ArrayBuffer.isView(data) && !within(data, o, n)) return this._fail(INVALID_VALUE);
          G.compressedTexSubImage3D(this._id, t, level, x, y, z, w, h, d, format, ...(typeof data === 'number' ? [data, +o || 0] : [part(data, o, n)]));
        }
        readPixels(x, y, w, h, format, type, dst, dstOffset) {
          if (typeof dst === 'number') return G.readPixelsOffset(this._id, x, y, w, h, format, type, dst);
          if (dst == null || !within(dst, dstOffset)) return this._fail(INVALID_VALUE);
          G.readPixels(this._id, x, y, w, h, format, type, part(dst, dstOffset));
        }

        // Programs.
        getFragDataLocation(p, name) { return this._ok(p, WebGLProgram) ? G.getFragDataLocation(this._id, p._name, String(name)) : -1; }
        uniformMatrix2x3fv(l, t, v, o, n) { this._matrix(l, 23, t, part(f32(v), o, n)); }
        uniformMatrix3x2fv(l, t, v, o, n) { this._matrix(l, 32, t, part(f32(v), o, n)); }
        uniformMatrix2x4fv(l, t, v, o, n) { this._matrix(l, 24, t, part(f32(v), o, n)); }
        uniformMatrix4x2fv(l, t, v, o, n) { this._matrix(l, 42, t, part(f32(v), o, n)); }
        uniformMatrix3x4fv(l, t, v, o, n) { this._matrix(l, 34, t, part(f32(v), o, n)); }
        uniformMatrix4x3fv(l, t, v, o, n) { this._matrix(l, 43, t, part(f32(v), o, n)); }
        uniformMatrix2fv(l, t, v, o, n) { this._matrix(l, 22, t, part(f32(v), o, n)); }
        uniformMatrix3fv(l, t, v, o, n) { this._matrix(l, 33, t, part(f32(v), o, n)); }
        uniformMatrix4fv(l, t, v, o, n) { this._matrix(l, 44, t, part(f32(v), o, n)); }
        _attrib(i, kind) { (this._attribKinds || (hide(this, { _attribKinds: [] }), this._attribKinds))[i] = kind; }
        vertexAttribI4i(i, x, y, z, w) { this._attrib(i, Int32Array); G.vertexAttribI4i(this._id, i, x, y, z, w); }
        vertexAttribI4ui(i, x, y, z, w) { this._attrib(i, Uint32Array); G.vertexAttribI4ui(this._id, i, x, y, z, w); }
        vertexAttribI4iv(i, v) { this._attrib(i, Int32Array); G.vertexAttribI4i(this._id, i, v[0], v[1], v[2], v[3]); }
        vertexAttribI4uiv(i, v) { this._attrib(i, Uint32Array); G.vertexAttribI4ui(this._id, i, v[0], v[1], v[2], v[3]); }
        vertexAttribIPointer(i, size, type, stride, offset) { G.vertexAttribIPointer(this._id, i, size, type, stride, offset); }
        vertexAttribDivisor(i, d) { G.vertexAttribDivisor(this._id, i, d); }
        drawArraysInstanced(m, f, c, n) { G.drawArrays(this._id, m, f, c, n); }
        drawElementsInstanced(m, c, t, o, n) { G.drawElements(this._id, m, c, t, o, n); }
        drawRangeElements(m, s, e, c, t, o) { G.drawRangeElements(this._id, m, s, e, c, t, o); }

        // Uniform blocks.
        getUniformBlockIndex(p, name) { return this._ok(p, WebGLProgram) ? G.getUniformBlockIndex(this._id, p._name, String(name)) : 0xFFFFFFFF; }
        uniformBlockBinding(p, i, b) { if (this._ok(p, WebGLProgram)) G.uniformBlockBinding(this._id, p._name, i, b); }
        getActiveUniformBlockName(p, i) { return this._ok(p, WebGLProgram) ? G.getActiveUniformBlockName(this._id, p._name, i) : null; }
        getActiveUniformBlockParameter(p, i, pname) {
          if (!this._ok(p, WebGLProgram)) return null;
          const v = G.getActiveUniformBlockParameter(this._id, p._name, i, pname);
          if (pname === 0x8A43) return new Uint32Array(v);                   // UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES
          if (pname === 0x8A44 || pname === 0x8A46) return !!v;             // REFERENCED_BY_VERTEX/FRAGMENT_SHADER
          return v;
        }
        getUniformIndices(p, names) { return this._ok(p, WebGLProgram) ? G.getUniformIndices(this._id, p._name, Array.from(names, String)) : null; }
        getActiveUniforms(p, indices, pname) {
          if (!this._ok(p, WebGLProgram)) return null;
          const v = G.getActiveUniforms(this._id, p._name, u32(indices), pname);
          return pname === 0x8A3E ? v.map(Boolean) : v;   // UNIFORM_IS_ROW_MAJOR
        }

        // Vertex arrays, queries, samplers, transform feedback, syncs.
        createVertexArray() { return this._new(WebGLVertexArrayObject, 'v', G.createVertexArray(this._id)); }
        deleteVertexArray(o) { this._delete(o, WebGLVertexArrayObject, 'v', G.deleteVertexArray); }
        isVertexArray(o) { return this._is(o, WebGLVertexArrayObject); }
        bindVertexArray(o) { if (!this._ok(o, WebGLVertexArrayObject, true)) return; if (o) o._bound = true; G.bindVertexArray(this._id, o ? o._name : 0); }
        createQuery() { return this._new(WebGLQuery, 'q', G.createQuery(this._id)); }
        deleteQuery(o) { this._delete(o, WebGLQuery, 'q', G.deleteQuery); }
        isQuery(o) { return this._is(o, WebGLQuery); }
        beginQuery(t, o) { if (!this._ok(o, WebGLQuery)) return; o._bound = true; G.beginQuery(this._id, t, o._name); }
        endQuery(t) { G.endQuery(this._id, t); }
        getQuery(t, p) { return this._of('q', G.getQuery(this._id, t, p)); }
        getQueryParameter(o, p) {
          if (!this._ok(o, WebGLQuery)) return null;
          const v = G.getQueryParameter(this._id, o._name, p);
          return p === 0x8867 ? !!v : v;   // QUERY_RESULT_AVAILABLE
        }
        createSampler() { return this._new(WebGLSampler, 'm', G.createSampler(this._id)); }
        deleteSampler(o) { this._delete(o, WebGLSampler, 'm', G.deleteSampler); }
        isSampler(o) { if (o) o._bound = true; return this._is(o, WebGLSampler); }
        bindSampler(unit, o) { if (this._ok(o, WebGLSampler, true)) G.bindSampler(this._id, unit, o ? o._name : 0); }
        samplerParameteri(o, p, v) { if (this._ok(o, WebGLSampler)) G.samplerParameteri(this._id, o._name, p, v); }
        samplerParameterf(o, p, v) { if (this._ok(o, WebGLSampler)) G.samplerParameterf(this._id, o._name, p, v); }
        getSamplerParameter(o, p) { return this._ok(o, WebGLSampler) ? G.getSamplerParameter(this._id, o._name, p) : null; }
        createTransformFeedback() { return this._new(WebGLTransformFeedback, 'x', G.createTransformFeedback(this._id)); }
        deleteTransformFeedback(o) { this._delete(o, WebGLTransformFeedback, 'x', G.deleteTransformFeedback); }
        isTransformFeedback(o) { return this._is(o, WebGLTransformFeedback); }
        bindTransformFeedback(t, o) { if (!this._ok(o, WebGLTransformFeedback, true)) return; if (o) o._bound = true; G.bindTransformFeedback(this._id, t, o ? o._name : 0); }
        beginTransformFeedback(mode) { G.beginTransformFeedback(this._id, mode); }
        endTransformFeedback() { G.endTransformFeedback(this._id); }
        pauseTransformFeedback() { G.pauseTransformFeedback(this._id); }
        resumeTransformFeedback() { G.resumeTransformFeedback(this._id); }
        transformFeedbackVaryings(p, names, mode) { if (this._ok(p, WebGLProgram)) G.transformFeedbackVaryings(this._id, p._name, Array.from(names, String), mode); }
        getTransformFeedbackVarying(p, i) {
          if (!this._ok(p, WebGLProgram)) return null;
          const v = G.getTransformFeedbackVarying(this._id, p._name, i);
          return v ? new WebGLActiveInfo(glKey, v[0], v[1], v[2]) : null;
        }
        fenceSync(condition, flags) {
          const n = G.fenceSync(this._id);
          return n ? new WebGLSync(glKey, this, n) : null;
        }
        isSync(o) { return o instanceof WebGLSync && o._ctx === this && !o._deleted; }
        deleteSync(o) { if (o instanceof WebGLSync && o._ctx === this && !o._deleted) { G.deleteSync(this._id, o._name); o._deleted = true; } }
        clientWaitSync(o, flags, timeout) { return this._ok(o, WebGLSync) ? G.clientWaitSync(this._id, o._name, flags) : 0x911D; }
        waitSync(o, flags, timeout) { this._ok(o, WebGLSync); }
        getSyncParameter(o, p) { return this._ok(o, WebGLSync) ? G.getSyncParameter(this._id, o._name, p) : null; }
      }
      for (const n of [1, 2, 3, 4]) {
        const f = G['uniform' + n + 'ui'];
        Object.defineProperty(WebGL2RenderingContext.prototype, 'uniform' + n + 'ui', {
          value: function (l, x, y, z, w) { if (this._loc(l)) f(this._id, l._loc, x, y, z, w); }, writable: true, configurable: true, enumerable: true });
        Object.defineProperty(WebGL2RenderingContext.prototype, 'uniform' + n + 'uiv', {
          value: function (l, v, o, len) { if (this._loc(l)) G.uniformv(this._id, l._loc, 20 + n, part(u32(v), o, len)); }, writable: true, configurable: true, enumerable: true });
        for (const t of ['f', 'i']) {
          const kind = t === 'f' ? n : 10 + n, arr = t === 'f' ? f32 : i32;
          Object.defineProperty(WebGL2RenderingContext.prototype, 'uniform' + n + t + 'v', {
            value: function (l, v, o, len) { if (this._loc(l)) G.uniformv(this._id, l._loc, kind, part(arr(v), o, len)); }, writable: true, configurable: true, enumerable: true });
        }
      }
      G.constants(WebGL2RenderingContext.prototype, true);
      G.constants(WebGL2RenderingContext, true);
      Object.defineProperty(WebGL2RenderingContext.prototype, 'TIMEOUT_IGNORED', { value: -1, enumerable: true });
      Object.defineProperty(WebGL2RenderingContext, 'TIMEOUT_IGNORED', { value: -1, enumerable: true });

      // What each extension needs of the driver, and what it gives a page.
      const always = { has: () => true };
      const ifGl = (name, make) => ({ has: () => G.hasGl(name), make });
      const plain = consts => () => Object.assign({}, consts);
      const extensions = {
        ANGLE_instanced_arrays: { ...always, make: ctx => ({
          VERTEX_ATTRIB_ARRAY_DIVISOR_ANGLE: 0x88FE,
          drawArraysInstancedANGLE: (m, f, c, n) => ctx._drawArraysInstanced(m, f, c, n),
          drawElementsInstancedANGLE: (m, c, t, o, n) => ctx._drawElementsInstanced(m, c, t, o, n),
          vertexAttribDivisorANGLE: (i, d) => G.vertexAttribDivisor(ctx._id, i, d) }) },
        EXT_blend_minmax: { ...always, make: plain({ MIN_EXT: 0x8007, MAX_EXT: 0x8008 }) },
        EXT_color_buffer_half_float: ifGl('GL_EXT_color_buffer_half_float', plain({ RGBA16F_EXT: 0x881A, RGB16F_EXT: 0x881B,
          FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE_EXT: 0x8211, UNSIGNED_NORMALIZED_EXT: 0x8C17 })),
        EXT_frag_depth: ifGl('GL_EXT_frag_depth', plain({})),
        EXT_shader_texture_lod: ifGl('GL_EXT_shader_texture_lod', plain({})),
        EXT_texture_filter_anisotropic: ifGl('GL_EXT_texture_filter_anisotropic', plain({ TEXTURE_MAX_ANISOTROPY_EXT: 0x84FE,
          MAX_TEXTURE_MAX_ANISOTROPY_EXT: 0x84FF })),
        OES_element_index_uint: { ...always, make: plain({}) },
        OES_fbo_render_mipmap: { ...always, make: plain({}) },
        OES_standard_derivatives: ifGl('GL_OES_standard_derivatives', plain({ FRAGMENT_SHADER_DERIVATIVE_HINT_OES: 0x8B8B })),
        OES_texture_float: ifGl('GL_OES_texture_float', plain({})),
        OES_texture_float_linear: ifGl('GL_OES_texture_float_linear', plain({})),
        OES_texture_half_float: ifGl('GL_OES_texture_half_float', plain({ HALF_FLOAT_OES: 0x8D61 })),
        OES_texture_half_float_linear: ifGl('GL_OES_texture_half_float_linear', plain({})),
        OES_vertex_array_object: { ...always, make: ctx => ({
          VERTEX_ARRAY_BINDING_OES: 0x85B5,
          createVertexArrayOES: () => ctx._new(WebGLVertexArrayObjectOES, 'v', G.createVertexArray(ctx._id)),
          deleteVertexArrayOES: o => ctx._delete(o, WebGLVertexArrayObjectOES, 'v', G.deleteVertexArray),
          isVertexArrayOES: o => ctx._is(o, WebGLVertexArrayObjectOES),
          bindVertexArrayOES: o => { if (!ctx._ok(o, WebGLVertexArrayObjectOES, true)) return; if (o) o._bound = true; G.bindVertexArray(ctx._id, o ? o._name : 0); } }) },
        WEBGL_color_buffer_float: ifGl('GL_EXT_color_buffer_float', plain({ RGBA32F_EXT: 0x8814, FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE_EXT: 0x8211,
          UNSIGNED_NORMALIZED_EXT: 0x8C17 })),
        WEBGL_compressed_texture_s3tc: ifGl('GL_EXT_texture_compression_s3tc', ctx => {
          ctx._compressed.push(0x83F0, 0x83F1, 0x83F2, 0x83F3);
          return { COMPRESSED_RGB_S3TC_DXT1_EXT: 0x83F0, COMPRESSED_RGBA_S3TC_DXT1_EXT: 0x83F1, COMPRESSED_RGBA_S3TC_DXT3_EXT: 0x83F2,
                   COMPRESSED_RGBA_S3TC_DXT5_EXT: 0x83F3 };
        }),
        WEBGL_compressed_texture_s3tc_srgb: ifGl('GL_EXT_texture_compression_s3tc_srgb', ctx => {
          ctx._compressed.push(0x8C4C, 0x8C4D, 0x8C4E, 0x8C4F);
          return { COMPRESSED_SRGB_S3TC_DXT1_EXT: 0x8C4C, COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT: 0x8C4D, COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT: 0x8C4E,
                   COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT: 0x8C4F };
        }),
        EXT_texture_compression_rgtc: ifGl('GL_EXT_texture_compression_rgtc', ctx => {
          ctx._compressed.push(0x8DBB, 0x8DBC, 0x8DBD, 0x8DBE);
          return { COMPRESSED_RED_RGTC1_EXT: 0x8DBB, COMPRESSED_SIGNED_RED_RGTC1_EXT: 0x8DBC, COMPRESSED_RED_GREEN_RGTC2_EXT: 0x8DBD,
                   COMPRESSED_SIGNED_RED_GREEN_RGTC2_EXT: 0x8DBE };
        }),
        EXT_texture_compression_bptc: ifGl('GL_EXT_texture_compression_bptc', ctx => {
          ctx._compressed.push(0x8E8C, 0x8E8D, 0x8E8E, 0x8E8F);
          return { COMPRESSED_RGBA_BPTC_UNORM_EXT: 0x8E8C, COMPRESSED_SRGB_ALPHA_BPTC_UNORM_EXT: 0x8E8D, COMPRESSED_RGB_BPTC_SIGNED_FLOAT_EXT: 0x8E8E,
                   COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT_EXT: 0x8E8F };
        }),
        WEBGL_compressed_texture_astc: ifGl('GL_KHR_texture_compression_astc_ldr', ctx => {
          const ext = { getSupportedProfiles: () => ['ldr'] };
          ['4x4', '5x4', '5x5', '6x5', '6x6', '8x5', '8x6', '8x8', '10x5', '10x6', '10x8', '10x10', '12x10', '12x12'].forEach((size, i) => {
            ext['COMPRESSED_RGBA_ASTC_' + size + '_KHR'] = 0x93B0 + i;
            ext['COMPRESSED_SRGB8_ALPHA8_ASTC_' + size + '_KHR'] = 0x93D0 + i;
            ctx._compressed.push(0x93B0 + i, 0x93D0 + i);
          });
          return ext;
        }),
        WEBGL_draw_buffers: ifGl('GL_EXT_draw_buffers', ctx => {
          const ext = { MAX_COLOR_ATTACHMENTS_WEBGL: 0x8CDF, MAX_DRAW_BUFFERS_WEBGL: 0x8824, drawBuffersWEBGL: list => G.drawBuffers(ctx._id, u32(list)) };
          for (let i = 0; i < 16; i++) { ext['COLOR_ATTACHMENT' + i + '_WEBGL'] = 0x8CE0 + i; ext['DRAW_BUFFER' + i + '_WEBGL'] = 0x8825 + i; }
          return ext;
        }),
        EXT_sRGB: { ...always, make: plain({ SRGB_EXT: 0x8C40, SRGB_ALPHA_EXT: 0x8C42, SRGB8_ALPHA8_EXT: 0x8C43,
          FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING_EXT: 0x8210 }) },
        EXT_float_blend: ifGl('GL_EXT_float_blend', plain({})),
        WEBGL_debug_renderer_info: { ...always, make: plain({ UNMASKED_VENDOR_WEBGL: 0x9245, UNMASKED_RENDERER_WEBGL: 0x9246 }) },
        WEBGL_depth_texture: { ...always, make: plain({ UNSIGNED_INT_24_8_WEBGL: 0x84FA }) },
        WEBGL_lose_context: { ...always, make: ctx => ({
          loseContext() {
            if (ctx.isContextLost()) return ctx._loseError(INVALID_OPERATION);
            G.lose(ctx._id);
            ctx._lose();
          },
          restoreContext() {
            if (!ctx.isContextLost() || !ctx._mayRestore) return ctx._loseError(INVALID_OPERATION);
            setTimeout(() => ctx._restore(), 0);
          } }) },
        KHR_parallel_shader_compile: { ...always, make: plain({ COMPLETION_STATUS_KHR: 0x91B1 }) },
      };
      // WebGL 2's: what it doesn't have already.
      const extensions2 = {
        EXT_color_buffer_float: ifGl('GL_EXT_color_buffer_float', plain({})),
        EXT_color_buffer_half_float: extensions.EXT_color_buffer_half_float,
        EXT_float_blend: extensions.EXT_float_blend,
        EXT_texture_compression_bptc: extensions.EXT_texture_compression_bptc,
        EXT_texture_compression_rgtc: extensions.EXT_texture_compression_rgtc,
        WEBGL_compressed_texture_astc: extensions.WEBGL_compressed_texture_astc,
        WEBGL_compressed_texture_s3tc_srgb: extensions.WEBGL_compressed_texture_s3tc_srgb,
        EXT_texture_filter_anisotropic: extensions.EXT_texture_filter_anisotropic,
        KHR_parallel_shader_compile: extensions.KHR_parallel_shader_compile,
        OES_texture_float_linear: extensions.OES_texture_float_linear,
        WEBGL_compressed_texture_s3tc: extensions.WEBGL_compressed_texture_s3tc,
        WEBGL_debug_renderer_info: extensions.WEBGL_debug_renderer_info,
        WEBGL_lose_context: extensions.WEBGL_lose_context,
      };

      const Context2 = { WebGL2RenderingContext: class { constructor() { throw new TypeError('Illegal constructor'); } } }.WebGL2RenderingContext;
      Object.defineProperty(Context2, 'name', { value: 'WebGL2RenderingContext', configurable: true });
      const methods = (to, from) => {
        for (const k of Reflect.ownKeys(from)) {
          if (k === 'constructor') continue;
          const d = Object.getOwnPropertyDescriptor(from, k);
          if (typeof k === 'string' && k[0] !== '_') d.enumerable = true;
          Object.defineProperty(to, k, d);
        }
      };
      methods(WebGLRenderingContext.prototype, proto);
      methods(Context2.prototype, proto);
      methods(Context2.prototype, WebGL2RenderingContext.prototype);
      G.constants(Context2, true);
      Object.defineProperty(Context2, 'TIMEOUT_IGNORED', { value: -1, enumerable: true });

      const get2d = P.getContext;
      isGl = (c) => glContexts.has(c);
      P.getContext = function getContext(type, attrs) {
        type = String(type);
        if (placeholders.has(this))
          throw new DOMException("Failed to execute 'getContext' on 'HTMLCanvasElement': Cannot get context from a canvas that has transferred its control to offscreen.", 'InvalidStateError');
        const had = glContexts.get(this);
        if (type === 'webgl' || type === 'experimental-webgl' || type === 'webgl2') {
          if (had) return !!had._webgl2 === (type === 'webgl2') ? had : null;
          if (contexts.has(this) || renderers.has(this)) return null;
          const a = Object.assign({ alpha: true, depth: true, stencil: false, antialias: true, premultipliedAlpha: true,
                                    preserveDrawingBuffer: false, powerPreference: 'default', failIfMajorPerformanceCaveat: false,
                                    desynchronized: false, xrCompatible: false }, attrs && typeof attrs === 'object' ? attrs : {});
          for (const k of ['alpha', 'depth', 'stencil', 'antialias', 'premultipliedAlpha', 'preserveDrawingBuffer',
                           'failIfMajorPerformanceCaveat', 'desynchronized', 'xrCompatible']) a[k] = !!a[k];
          const two = type === 'webgl2';
          const id = G.create(this, a.alpha, a.depth, a.stencil, a.antialias, a.premultipliedAlpha, two, a.preserveDrawingBuffer);
          if (!id) {
            this.dispatchEvent(new WebGLContextEvent('webglcontextcreationerror', { statusMessage: 'no WebGL context could be made' }));
            return null;
          }
          a.antialias = G.antialiased(id);
          const ctx = new GLContext(glKey, this, id, a);
          Object.setPrototypeOf(ctx, two ? Context2.prototype : WebGLRenderingContext.prototype);
          glContexts.set(this, ctx);
          return ctx;
        }
        if (had) return null;
        return get2d.call(this, type, attrs);
      };
      for (const [name, value] of [['WebGLRenderingContext', WebGLRenderingContext], ['WebGLBuffer', WebGLBuffer],
                                   ['WebGLTexture', WebGLTexture], ['WebGLFramebuffer', WebGLFramebuffer], ['WebGLRenderbuffer', WebGLRenderbuffer],
                                   ['WebGLShader', WebGLShader], ['WebGLProgram', WebGLProgram], ['WebGLUniformLocation', WebGLUniformLocation],
                                   ['WebGLActiveInfo', WebGLActiveInfo], ['WebGLShaderPrecisionFormat', WebGLShaderPrecisionFormat],
                                   ['WebGLContextEvent', WebGLContextEvent], ['WebGLObject', WebGLObject],
                                   ['WebGLVertexArrayObjectOES', WebGLVertexArrayObjectOES], ['WebGL2RenderingContext', Context2],
                                   ['WebGLQuery', WebGLQuery], ['WebGLSampler', WebGLSampler], ['WebGLTransformFeedback', WebGLTransformFeedback],
                                   ['WebGLVertexArrayObject', WebGLVertexArrayObject], ['WebGLSync', WebGLSync]]) {
        Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });
        Object.defineProperty(value.prototype, Symbol.toStringTag, { value: name, configurable: true });
      }
    }
  }

  // FontFace and document.fonts. A style sheet's fonts are loaded by the renderer, and to
  // scripts are loaded always. A face a script makes is fetched when it's asked to load, and
  // is the page's once it's in document.fonts: the renderer has it as an @font-face of its
  // own (__xwebFontRules). (They were all said to be loaded and none was ever used: text in
  // one was in another font, an icon font's icons were boxes.)
  const faceRules = new WeakMap();   // a face's {source: as an src descriptor's, resolve, reject}
  const fontRules = global.__xwebFontRules || (() => {});
  delete global.__xwebFontRules;
  class FontFace {
    constructor(family, source, descriptors) {
      if (arguments.length < 2) throw new TypeError("Failed to construct 'FontFace': 2 arguments required, but only " + arguments.length + ' present.');
      const d = descriptors || {};
      this.family = String(family).replace(/^["']|["']$/g, '');
      this.style = d.style || 'normal';
      this.weight = String(d.weight || 'normal');
      this.stretch = d.stretch || 'normal';
      this.unicodeRange = d.unicodeRange || 'U+0-10FFFF';
      this.display = d.display || 'auto';
      this.featureSettings = d.featureSettings || 'normal';
      this.variant = d.variant || 'normal';
      this.status = 'unloaded';
      const own = {};
      this.loaded = new Promise((resolve, reject) => { own.resolve = resolve; own.reject = reject; });
      this.loaded.catch(() => {});
      const buffer = source instanceof ArrayBuffer ? new Uint8Array(source) : ArrayBuffer.isView(source) ? new Uint8Array(source.buffer, source.byteOffset, source.byteLength) : null;
      if (buffer) {
        let text = '';
        for (let i = 0; i < buffer.length; i += 8192) text += String.fromCharCode.apply(null, buffer.subarray(i, i + 8192));
        own.source = 'url("data:font/otf;base64,' + btoa(text) + '")';
      } else {
        const base = typeof document === 'object' && document ? document.baseURI : location.href;
        own.source = String(source).replace(/url\(\s*(?:"([^"]*)"|'([^']*)'|([^)'"\s]*))\s*\)/g, (all, a, b, c) => {
          const at = a ?? b ?? c;
          try { return 'url("' + new URL(at, base).href + '")'; } catch (e) { return all; }
        });
      }
      faceRules.set(this, own);
      if (buffer) { this.status = 'loaded'; own.resolve(this); }
    }
    load() {
      if (this.status !== 'unloaded') return this.loaded;
      const own = faceRules.get(this), urls = Array.from(own.source.matchAll(/url\("([^"]*)"\)/g), m => m[1]);
      this.status = 'loading';
      const failed = () => {
        this.status = 'error';
        own.reject(new DOMException('A network error occurred.', 'NetworkError'));
      };
      const next = () => {
        if (!urls.length) return failed();
        fetch(urls.shift()).then(r => r.ok ? r.arrayBuffer() : Promise.reject()).then(() => { this.status = 'loaded'; own.resolve(this); }).catch(next);
      };
      if (/(^|,)\s*local\(/.test(own.source)) { this.status = 'loaded'; own.resolve(this); }   // (one of the system's, if it has it)
      else next();
      return this.loaded;
    }
  }
  {
    const familiesOf = (font) => {
      // The family list at the end of a font shorthand ("italic 700 16px 'A B', serif").
      const m = /(?:^|\s)(?:[\d.]+(?:px|pt|em|rem|%)|xx?-small|small|medium|large|xx?-large)(?:\/\S+)?\s+(.+)$/.exec(String(font).trim());
      const list = m ? m[1] : String(font);
      return list.split(',').map(f => f.trim().replace(/^["']|["']$/g, '')).filter(Boolean);
    };
    const added = new Set();
    const tellRules = () => {
      let text = '';
      const plain = (v) => String(v).replace(/[;{}\\<]/g, '');   // (a descriptor's, and no more than that)
      for (const f of added)
        text += '@font-face{font-family:"' + f.family.replace(/[\\"\n\r\f]/g, (c) => '\\' + c.charCodeAt(0).toString(16) + ' ') + '";src:' + faceRules.get(f).source.replace(/[{}<]/g, '') +
          ';font-style:' + plain(f.style) + ';font-weight:' + plain(f.weight) + ';font-stretch:' + plain(f.stretch) + ';unicode-range:' + plain(f.unicodeRange) + '}\n';
      fontRules(text);
    };
    const fonts = new (class FontFaceSet extends EventTarget {
      constructor() { super(); this.status = 'loaded'; this.onloading = this.onloadingdone = this.onloadingerror = null; }
      get ready() { return Promise.resolve(this); }
      get size() { return added.size; }
      load(font) {
        const names = familiesOf(font), mine = Array.from(added).filter(f => names.some(n => n.toLowerCase() === f.family.toLowerCase()));
        if (mine.length) return Promise.all(mine.map(f => f.load()));
        return Promise.resolve(names.length ? [new FontFace(names[0], new ArrayBuffer(0))] : []);
      }
      check() { return true; }
      add(face) {
        if (!faceRules.has(face)) throw new TypeError("Failed to execute 'add' on 'FontFaceSet': parameter 1 is not of type 'FontFace'.");
        if (!added.has(face)) { added.add(face); tellRules(); }
        return this;
      }
      delete(face) { const had = added.delete(face); if (had) tellRules(); return had; }
      has(face) { return added.has(face); }
      clear() { if (added.size) { added.clear(); tellRules(); } }
      forEach(cb, thisArg) { for (const f of added) cb.call(thisArg, f, f, this); }
      values() { return added.values(); }
      keys() { return added.values(); }
      entries() { return added.entries(); }
      [Symbol.iterator]() { return added.values(); }
    })();
    Object.defineProperty(document, 'fonts', { value: fonts, configurable: true, enumerable: true });
    Object.defineProperty(global, 'FontFace', { value: FontFace, writable: true, configurable: true });
    Object.defineProperty(global, 'FontFaceSet', { value: fonts.constructor, writable: true, configurable: true });
  }
  // matchMedia's lists: whether they match now, and a "change" event when the window's
  // size has changed that. (Those listened to are kept: they've to be told.)
  if (typeof global.matchMedia === 'function') {
    const ask = global.matchMedia, listened = new Set(), init = Symbol('init');
    class MediaQueryListEvent extends Event {
      constructor(type, o = {}) {
        super(type, o);
        Object.defineProperties(this, { media: { value: String(o.media || ''), enumerable: true }, matches: { value: !!o.matches, enumerable: true } });
      }
    }
    class MediaQueryList extends EventTarget {
      #media; #was; #onchange = null;
      constructor(key, query) {
        if (key !== init) throw new TypeError('Illegal constructor');
        super();
        const r = ask(query);
        this.#media = r.media;
        this.#was = r.matches;
      }
      get media() { return this.#media; }
      get matches() { return ask(this.#media).matches; }
      get onchange() { return this.#onchange; }
      set onchange(f) {
        if (this.#onchange) super.removeEventListener('change', this.#onchange);
        this.#onchange = typeof f === 'function' ? f : null;
        if (this.#onchange) this.addEventListener('change', this.#onchange);
      }
      addEventListener(type, ...rest) {
        if (type === 'change' && !listened.has(this)) { this.#was = this.matches; listened.add(this); }
        return super.addEventListener(type, ...rest);
      }
      addListener(f) { if (f) this.addEventListener('change', f); }
      removeListener(f) { if (f) this.removeEventListener('change', f); }
      static told(list) {
        const now = list.matches;
        if (now === list.#was) return;
        list.#was = now;
        list.dispatchEvent(new MediaQueryListEvent('change', { media: list.#media, matches: now }));
      }
    }
    const told = MediaQueryList.told;
    delete MediaQueryList.told;
    Object.defineProperty(global, 'matchMedia', { value: function matchMedia(query) { return new MediaQueryList(init, query); }, writable: true, configurable: true, enumerable: true });
    Object.defineProperty(global, 'MediaQueryList', { value: MediaQueryList, writable: true, configurable: true });
    Object.defineProperty(global, 'MediaQueryListEvent', { value: MediaQueryListEvent, writable: true, configurable: true });
    Object.defineProperty(global, '__xwebMediaChanged', { value: () => { for (const list of [...listened]) try { told(list); } catch (e) { console.error(e); } } });
  }
  // window.postMessage, to this window (the only one a page here has): a "message"
  // event as a task, if the target origin allows. Schedulers use it to yield.
  {
    const post = function postMessage(data, targetOrigin, transfer) {
      let target = targetOrigin;
      if (targetOrigin && typeof targetOrigin === 'object') target = targetOrigin.targetOrigin;
      target = target === undefined ? '/' : String(target);
      const origin = location.origin;
      if (target !== '*' && target !== '/') {
        let wanted;
        try { wanted = new URL(target).origin; } catch (e) { throw new DOMException('the target origin is not a valid URL', 'SyntaxError'); }
        if (wanted !== origin) return;
      }
      const ports = portsOf(transfer || targetOrigin), now = ports.map(movePort), copy = cloneWith(data, ports, now);
      queueTask(() => {
        const e = new MessageEvent('message', { data: copy, origin, source: global, lastEventId: '', ports: now });
        global.dispatchEvent(e);
      });
    };
    Object.defineProperty(global, 'postMessage', { value: post, writable: true, configurable: true, enumerable: true });
  }
  for (const [name, value] of [['MessageChannel', MessageChannel], ['MessagePort', MessagePort], ['BroadcastChannel', BroadcastChannel]])
    if (!global[name]) Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });

  for (const [name, value] of [['Blob', Blob], ['File', File], ['FormData', FormData], ['Headers', Headers], ['Request', Request],
                               ['Response', Response], ['fetch', fetch], ['XMLHttpRequest', XMLHttpRequest],
                               ['structuredClone', structuredClone], ['requestIdleCallback', requestIdleCallback],
                               ['cancelIdleCallback', cancelIdleCallback], ['IntersectionObserver', IntersectionObserver],
                               ['ResizeObserver', ResizeObserver], ['ResizeObserverEntry', ResizeObserverEntry],
                               ['ResizeObserverSize', ResizeObserverSize], ['DOMException', DOMException],
                               ['PerformanceObserver', PerformanceObserver], ['Intl', Intl]])
    Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });
  for (const [name, value] of [['URL', URL], ['URLSearchParams', URLSearchParams], ['AbortController', AbortController],
                               ['AbortSignal', AbortSignal], ['NodeFilter', NodeFilter], ['TreeWalker', TreeWalker],
                               ['NodeIterator', NodeIterator]])
    Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });

  // crypto.subtle (Web Cryptography), what pages use of it: digest (SHA-1/256/384/512);
  // AES-CBC, AES-CTR, AES-GCM and HMAC keys (raw, generated or imported); encrypt,
  // decrypt, sign, verify; exportKey raw; ECDH on P-256/384/521 (raw, spki and jwk keys;
  // deriveBits, deriveKey). The arithmetic is native (__xwebSubtle).
  // A message between a page and its workers, as it goes from one script engine to
  // another: a flat list of primitives and ArrayBuffers (the engines copy those), which
  // decode() makes into the value again. Structured clone's types, cycles kept.
  const wire = (() => {
    const fail = (what) => { throw domException(what + ' could not be cloned.', 'DataCloneError'); };
    const encode = (value, ports = []) => {
      const out = [], refs = new Map();
      const put = (v) => {
        if (v === null || (typeof v !== 'object' && typeof v !== 'function')) {
          if (typeof v === 'symbol') fail('A symbol');
          if (typeof v === 'bigint') out.push('n', String(v)); else out.push('p', v);
          return;
        }
        if (typeof v === 'function') fail('A function');
        if (v instanceof MessagePort && ports.includes(v)) { out.push('T', ports.indexOf(v)); return; }
        if (refs.has(v)) { out.push('X', refs.get(v)); return; }
        refs.set(v, refs.size);
        if (offscreen.is(v)) {
          if (!ports.canvases || !ports.canvases.includes(v)) fail('An OffscreenCanvas');
          const [w, h, port] = offscreen.send(v);
          out.push('C', w, h, port ? ports.push(port) - 1 : -1);
        } else if (offscreen.isBitmap(v)) {
          const [w, h, px, none] = offscreen.bitmap(v);
          out.push('J', w, h, px, none);
        } else if (typeof ImageData === 'function' && v instanceof ImageData) {
          out.push('I', v.width, v.height);
          put(v.data);
        } else if (Array.isArray(v)) {
          const keys = Object.keys(v);
          out.push('A', v.length, keys.length);
          for (const k of keys) { out.push(k); put(v[k]); }
        } else if (v instanceof ArrayBuffer) out.push('B', v);
        else if (ArrayBuffer.isView(v)) {
          const dv = v instanceof DataView;
          out.push('V', dv ? 'DataView' : v.constructor.name, v.byteOffset, dv ? v.byteLength : v.length);
          put(v.buffer);
        } else if (v instanceof Date) out.push('D', v.getTime());
        else if (v instanceof RegExp) out.push('R', v.source, v.flags);
        else if (v instanceof Map) { out.push('M', v.size); for (const [k, x] of v) { put(k); put(x); } }
        else if (v instanceof Set) { out.push('S', v.size); for (const x of v) put(x); }
        else if (v instanceof Error) out.push('E', String(v.name), String(v.message), String(v.stack || ''));
        else if (v instanceof Blob) {
          out.push('L', v.type, v instanceof File ? v.name : null, v instanceof File ? v.lastModified : 0);
          put(v[bytes].slice().buffer);
        } else if (v instanceof Boolean || v instanceof Number || v instanceof String) out.push('W', v.valueOf());
        else if (typeof Node === 'function' && v instanceof Node) fail('A DOM node');
        else if (v instanceof Promise || v instanceof WeakMap || v instanceof WeakSet || v instanceof MessagePort) fail('This object');
        else {
          const keys = Object.keys(v);
          out.push('O', keys.length);
          for (const k of keys) { out.push(k); put(v[k]); }
        }
      };
      put(value);
      for (const b of ports.bitmaps || []) b.close();
      return out;
    };
    const decode = (items, ports = []) => {
      let i = 0, hidden = Infinity;
      const refs = [];
      const take = () => {
        const tag = items[i++];
        switch (tag) {
          case 'p': return items[i++];
          case 'n': return BigInt(items[i++]);
          case 'X': return refs[items[i++]];
          case 'T': return ports[items[i++]];
          case 'A': {
            const a = new Array(items[i++]), n = items[i++];
            refs.push(a);
            for (let k = 0; k < n; k++) { const key = items[i++]; a[key] = take(); }
            return a;
          }
          case 'O': {
            const o = {}, n = items[i++];
            refs.push(o);
            for (let k = 0; k < n; k++) { const key = items[i++]; o[key] = take(); }
            return o;
          }
          case 'B': { const b = items[i++]; refs.push(b); return b; }
          case 'V': {
            const kind = items[i++], off = items[i++], len = items[i++], slot = refs.length;
            refs.push(null);
            const buffer = take();
            const C = kind === 'DataView' ? DataView : global[kind];
            if (typeof C !== 'function' || !(C === DataView || ArrayBuffer.isView(C.prototype) || C.BYTES_PER_ELEMENT)) fail('A view');
            return refs[slot] = new C(buffer, off, len);
          }
          case 'D': { const d = new Date(items[i++]); refs.push(d); return d; }
          case 'R': { const r = new RegExp(items[i++], items[i++]); refs.push(r); return r; }
          case 'M': { const m = new Map(), n = items[i++]; refs.push(m); for (let k = 0; k < n; k++) { const key = take(); m.set(key, take()); } return m; }
          case 'S': { const s = new Set(), n = items[i++]; refs.push(s); for (let k = 0; k < n; k++) s.add(take()); return s; }
          case 'E': {
            const name = items[i++], message = items[i++], stack = items[i++];
            const C = { EvalError, RangeError, ReferenceError, SyntaxError, TypeError, URIError }[name] || Error;
            const e = new C(message);
            if (stack) Object.defineProperty(e, 'stack', { value: stack, writable: true, configurable: true });
            refs.push(e);
            return e;
          }
          case 'L': {
            const type = items[i++], name = items[i++], modified = items[i++], slot = refs.length;
            refs.push(null);
            const b = take();
            return refs[slot] = name === null ? new Blob([b], { type }) : new File([b], name, { type, lastModified: modified });
          }
          case 'W': { const w = Object(items[i++]); refs.push(w); return w; }
          case 'C': {
            const w = items[i++], h = items[i++], at = items[i++];
            if (at >= 0) hidden = Math.min(hidden, at);
            const c = offscreen.receive(w, h, at >= 0 ? ports[at] : null);
            refs.push(c);
            return c;
          }
          case 'J': { const b = offscreen.bitmapFrom(items[i++], items[i++], items[i++], items[i++]); refs.push(b); return b; }
          case 'I': {
            const w = items[i++], h = items[i++], slot = refs.length;
            refs.push(null);
            return refs[slot] = new ImageData(take(), w, h);
          }
          default: fail('A message');
        }
      };
      const value = take();
      if (hidden < ports.length) ports.length = hidden;   // (a canvas's own, not the message's)
      return value;
    };
    return { encode, decode, portsOf, sendPort, takePort };
  })();
  Object.defineProperty(global, '__xwebWire', { value: wire, configurable: true });

  // A framed page's window.parent and top: its page's window, as one of another origin
  // looks (postMessage, and little else to reach).
  let parentWindow = null, topWindow = null;
  if (global.__xwebFramed) {
    delete global.__xwebFramed;
    const outer = (toTop) => ({
      postMessage(data, targetOrigin, transfer) {
        let target = targetOrigin && typeof targetOrigin === 'object' ? targetOrigin.targetOrigin : targetOrigin;
        target = target === undefined ? '/' : String(target);
        const ports = portsOf(transfer || targetOrigin);
        if (typeof parentPost === 'function') parentPost(wire.encode(data, ports), target === '/' ? location.origin : target, toTop, ports.map(sendPort));
      },
      focus() {}, blur() {}, close() {},
      get closed() { return false; }, get length() { return 1; }, get opener() { return null; },
      get location() { throw domException("Blocked a frame from accessing a cross-origin frame.", 'SecurityError'); },
      get document() { throw domException("Blocked a frame from accessing a cross-origin frame.", 'SecurityError'); },
    });
    parentWindow = outer(false);
    // (In a frame itself framed: the page at the top is another window.)
    topWindow = location.ancestorOrigins && location.ancestorOrigins.length > 1 ? outer(true) : parentWindow;
    // The page's other frames, by their names (parent.frames[name]): windows messages go
    // to, as one of another origin looks (reCAPTCHA's challenge frame talks to its checkbox's).
    const siblings = new Map();
    const sibling = (n) => {
      let w = siblings.get(n);
      if (w) return w;
      w = {
        postMessage(data, targetOrigin, transfer) {
          let target = targetOrigin && typeof targetOrigin === 'object' ? targetOrigin.targetOrigin : targetOrigin;
          target = target === undefined ? '/' : String(target);
          const ports = portsOf(transfer || targetOrigin);
          if (typeof siblingPost === 'function') siblingPost(n, wire.encode(data, ports), target === '/' ? location.origin : target, ports.map(sendPort));
        },
        focus() {}, blur() {}, close() {},
        get closed() { return false; }, get length() { return 0; }, get opener() { return null; },
        get parent() { return parentWindow; }, get top() { return topWindow; },
        get location() { throw domException("Blocked a frame from accessing a cross-origin frame.", 'SecurityError'); },
        get document() { throw domException("Blocked a frame from accessing a cross-origin frame.", 'SecurityError'); },
      };
      for (const k of ['self', 'window', 'frames']) Object.defineProperty(w, k, { get() { return w; }, configurable: true });
      if (siblings.size < 64) siblings.set(n, w);
      return w;
    };
    global.__xwebSibling = sibling;
    const names = () => (typeof siblingNames === 'function' ? siblingNames() : []);
    const named = (t, k) => typeof k === 'string' && k !== '' && !Reflect.has(t, k) && names().includes(k);
    const withFrames = (w) => new Proxy(w, {
      get(t, k, r) { return named(t, k) ? sibling(k) : Reflect.get(t, k, r); },
      has(t, k) { return Reflect.has(t, k) || named(t, k); },
    });
    const wasTop = topWindow === parentWindow;
    parentWindow = withFrames(parentWindow);
    if (wasTop) topWindow = parentWindow;
    for (const w of new Set([parentWindow, topWindow])) {
      for (const k of ['self', 'window', 'frames']) Object.defineProperty(w, k, { get() { return w; }, configurable: true });
      Object.defineProperty(w, 'parent', { get() { return topWindow; }, configurable: true });   // (frames go 3 deep at most: near enough)
      Object.defineProperty(w, 'top', { get() { return topWindow; }, configurable: true });
    }
    Object.defineProperty(global, 'parent', { get() { return parentWindow; }, set(v) {}, configurable: true, enumerable: true });
    Object.defineProperty(global, 'top', { get() { return topWindow; }, set(v) {}, configurable: true, enumerable: true });
    Object.defineProperty(global, 'frameElement', { value: null, writable: true, configurable: true, enumerable: true });
  }
  // A message from the page this one's framed in, or from a frame of this one: a task.
  const siblingOf = global.__xwebSibling;
  delete global.__xwebSibling;
  Object.defineProperty(global, '__xwebFrameMessage', { value: (items, origin, iframe, ids = [], fromSibling) => {
    const ports = ids.map(takePort);
    let data;
    try { data = wire.decode(items, ports); } catch (e) { return; }
    queueTask(() => {
      const source = typeof fromSibling === 'string' && siblingOf ? siblingOf(fromSibling) : iframe ? iframe.contentWindow : parentWindow;
      global.dispatchEvent(new MessageEvent('message', { data, origin, source, lastEventId: '', ports }));
    });
  }, configurable: true });

  // Web Workers: new Worker(url) runs that script in an engine of its own, on its own
  // thread; postMessage and "message" events go between (by wire, above).
  if (typeof __xwebWorkerStart === 'function') {
    const start = __xwebWorkerStart, post = __xwebWorkerPost, stop = __xwebWorkerStop;
    for (const k of ['__xwebWorkerStart', '__xwebWorkerPost', '__xwebWorkerStop']) delete global[k];
    const live = new Map(), state = new WeakMap();
    let lastId = 0;
    class Worker extends EventTarget {
      constructor(url, options = {}) {
        super();
        if (arguments.length < 1) throw new TypeError("Failed to construct 'Worker': 1 argument required, but only 0 present.");
        let href;
        try { href = new URL(String(url), typeof document === 'object' && document ? document.baseURI : location.href).href; }
        catch (e) { throw domException("Failed to construct 'Worker': The URL '" + url + "' is invalid.", 'SyntaxError'); }
        const id = ++lastId, w = { id, ended: false };
        state.set(this, w);
        live.set(id, this);
        this.onmessage = null; this.onerror = null; this.onmessageerror = null;
        const name = options && options.name !== undefined ? String(options.name) : '';
        const type = options && options.type !== undefined ? String(options.type) : 'classic';
        if (type !== 'classic' && type !== 'module')
          throw new TypeError(`Failed to construct 'Worker': Failed to read the 'type' property from 'WorkerOptions': The provided value '${type}' is not a valid enum value of type WorkerType.`);
        const begin = (source) => {
          if (w.ended) return;
          start(id, href, source, name, type === 'module');
        };
        const failed = () => {
          if (w.ended) return;
          w.ended = true;
          live.delete(id);
          stop(id);
          this.dispatchEvent(new Event('error', { cancelable: true }));
        };
        if (href.startsWith('blob:')) {
          const b = blobUrls.get(href);
          if (b) begin(new TextDecoder().decode(b[bytes])); else queueTask(failed);
        } else {
          fetch(href).then((r) => { if (!r.ok) throw new Error(String(r.status)); return r.text(); }).then(begin, failed);
        }
      }
      postMessage(message, transfer) {
        const w = state.get(this);
        if (!w) throw new TypeError('Illegal invocation');
        const list = Array.isArray(transfer) ? transfer : (transfer && transfer.transfer) || [];
        const ports = portsOf(transfer), items = wire.encode(message, ports);
        if (w.ended) return;
        post(w.id, items, list, ports.map(sendPort));
      }
      terminate() {
        const w = state.get(this);
        if (!w || w.ended) return;
        w.ended = true;
        live.delete(w.id);
        stop(w.id);
      }
      get [Symbol.toStringTag]() { return 'Worker'; }
    }
    Object.defineProperty(global, '__xwebWorkerEvent', { value: (id, kind, payload, ids) => {
      const w = live.get(id);
      if (!w) return;
      if (kind === 'message') {
        const ports = ids.map(takePort);
        let data;
        try { data = wire.decode(payload, ports); } catch (e) { w.dispatchEvent(new MessageEvent('messageerror', {})); return; }
        w.dispatchEvent(new MessageEvent('message', { data, origin: '', lastEventId: '', ports }));
      } else if (kind === 'error') {
        w.dispatchEvent(new ErrorEvent('error', { message: String(payload), cancelable: true }));
      }
    }, configurable: true });
    Object.defineProperty(global, 'Worker', { value: Worker, writable: true, configurable: true, enumerable: false });
  }

  if (typeof crypto === 'object' && crypto && !crypto.subtle && typeof __xwebSubtle === 'function') {
    const native = __xwebSubtle;
    const slots = new WeakMap();
    const canonical = { 'aes-cbc': 'AES-CBC', 'aes-ctr': 'AES-CTR', 'aes-gcm': 'AES-GCM', 'hmac': 'HMAC', 'ecdh': 'ECDH', 'ecdsa': 'ECDSA', 'pbkdf2': 'PBKDF2', 'hkdf': 'HKDF',
                        'rsa-oaep': 'RSA-OAEP', 'rsassa-pkcs1-v1_5': 'RSASSA-PKCS1-v1_5', 'rsa-pss': 'RSA-PSS',
                        'sha-1': 'SHA-1', 'sha-256': 'SHA-256', 'sha-384': 'SHA-384', 'sha-512': 'SHA-512' };
    const fail = (name, message) => { throw domException(message, name); };
    const algorithm = (a) => {
      if (typeof a === 'string') a = { name: a };
      if (!a || typeof a !== 'object' || a.name === undefined) throw new TypeError("Algorithm: the 'name' member is required");
      const name = canonical[String(a.name).toLowerCase()];
      if (!name) fail('NotSupportedError', 'Unrecognized algorithm name');
      return Object.assign({}, a, { name });
    };
    const hashOf = (a) => { const h = algorithm(a.hash); if (!h.name.startsWith('SHA-')) fail('NotSupportedError', 'Unrecognized hash'); return h.name; };
    const bytesOf = (d, what) => {
      if (d instanceof ArrayBuffer) return new Uint8Array(d.slice(0));
      if (ArrayBuffer.isView(d)) return new Uint8Array(d.buffer, d.byteOffset, d.byteLength).slice();
      throw new TypeError("Failed to execute '" + what + "' on 'SubtleCrypto': The provided value is not of type '(ArrayBuffer or ArrayBufferView)'.");
    };
    class CryptoKey {
      constructor() { throw new TypeError('Illegal constructor'); }
      get type() { return slots.get(this).type; }
      get extractable() { return slots.get(this).extractable; }
      get algorithm() { return slots.get(this).algorithm; }
      get usages() { return slots.get(this).usages.slice(); }
      get [Symbol.toStringTag]() { return 'CryptoKey'; }
    }
    // What keys are made from: a password, or another secret.
    const isKdf = (name) => name === 'PBKDF2' || name === 'HKDF';
    const isRsa = (name) => name.startsWith('RSA');
    const isEc = (name) => name === 'ECDH' || name === 'ECDSA';
    const makeKey = (alg, raw, extractable, usages) => {
      const k = Object.create(CryptoKey.prototype);
      const shown = alg.name === 'HMAC' ? { name: 'HMAC', hash: { name: alg.hash }, length: raw.length * 8 } : isKdf(alg.name) ? { name: alg.name } : { name: alg.name, length: raw.length * 8 };
      slots.set(k, { type: 'secret', extractable: !!extractable, algorithm: Object.freeze(shown), usages: Object.freeze([...usages]), raw, hash: alg.hash });
      return k;
    };
    const allowed = { 'AES-CBC': ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey'], 'AES-CTR': ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey'],
                      'AES-GCM': ['encrypt', 'decrypt', 'wrapKey', 'unwrapKey'], 'HMAC': ['sign', 'verify'], 'ECDH': ['deriveKey', 'deriveBits'],
                      'ECDSA': ['sign'], 'PBKDF2': ['deriveKey', 'deriveBits'], 'HKDF': ['deriveKey', 'deriveBits'],
                      'RSA-OAEP': ['decrypt', 'unwrapKey'], 'RSASSA-PKCS1-v1_5': ['sign'], 'RSA-PSS': ['sign'] };
    // ECDH's and ECDSA's keys: a public one is its point (04 || x || y); a private one its scalar, and
    // its point (for jwk). Neither is a secret key's raw bytes.
    const curves = { 'P-256': 32, 'P-384': 48, 'P-521': 66 };
    const curveOf = (a) => {
      if (a.namedCurve === undefined) throw new TypeError("EcKeyImportParams: the 'namedCurve' member is required");
      const c = String(a.namedCurve);
      if (!curves[c]) fail('NotSupportedError', 'Unrecognized namedCurve');
      return c;
    };
    const makeEcKey = (name, curve, type, point, scalar, extractable, usages) => {
      const k = Object.create(CryptoKey.prototype);
      slots.set(k, { type, extractable: !!extractable, algorithm: Object.freeze({ name, namedCurve: curve }), usages: Object.freeze([...usages]),
                     curve, point, scalar });
      return k;
    };
    const b64url = (bytes) => btoa(String.fromCharCode(...bytes)).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
    const unb64url = (s, what) => {
      if (typeof s !== 'string') fail('DataError', 'The JWK member "' + what + '" is missing');
      let b;
      try { b = atob(s.replace(/-/g, '+').replace(/_/g, '/') + '==='.slice((s.length + 3) % 4)); } catch (e) { fail('DataError', 'The JWK member "' + what + '" is not base64url'); }
      return Uint8Array.from(b, (c) => c.charCodeAt(0));
    };
    const nativeBytes = (...what) => { const out = native(...what); return out === null ? null : new Uint8Array(out); };
    // Usages: ECDH's public key has none, its private one deriveKey/deriveBits; ECDSA's
    // public one verify (or none), its private one sign.
    const ecUsages = (name, type, usages) => {
      usages = [...usages];
      if (type === 'public') { if (usages.some((u) => name !== 'ECDSA' || u !== 'verify')) fail('SyntaxError', 'Cannot create a key using the specified key usages.'); return usages; }
      return checkUsages(name, usages);
    };
    const importEc = (format, keyData, a, extractable, usages) => {
      const curve = curveOf(a), size = curves[curve];
      let type = 'public', point = null, scalar = null;
      if (format === 'raw') point = nativeBytes('ec-point', curve, null, bytesOf(keyData, 'importKey'));
      else if (format === 'spki') point = nativeBytes('ec-from-spki', curve, null, bytesOf(keyData, 'importKey'));
      else if (format === 'pkcs8') {
        const both = nativeBytes('ec-from-pkcs8', curve, null, bytesOf(keyData, 'importKey'));
        type = 'private';
        if (both) { scalar = both.slice(0, size); point = both.slice(size); }
      } else if (format === 'jwk') {
        if (!keyData || typeof keyData !== 'object' || keyData.kty !== 'EC') fail('DataError', 'The JWK "kty" member was not "EC"');
        if (keyData.crv !== curve) fail('DataError', 'The JWK "crv" member does not match the namedCurve');
        const x = unb64url(keyData.x, 'x'), y = unb64url(keyData.y, 'y');
        if (x.length !== size || y.length !== size) fail('DataError', 'The JWK "x" or "y" member is the wrong length');
        const uncompressed = new Uint8Array(1 + 2 * size); uncompressed[0] = 4; uncompressed.set(x, 1); uncompressed.set(y, 1 + size);
        point = nativeBytes('ec-point', curve, null, uncompressed);
        if (keyData.d !== undefined) {
          type = 'private';
          scalar = unb64url(keyData.d, 'd');
          const own = scalar.length === size ? nativeBytes('ec-public', curve, null, scalar) : null;
          if (!own || !point || own.length !== point.length || own.some((b, i) => b !== point[i])) fail('DataError', 'The JWK "d" member does not match its public key');
        }
      } else fail('NotSupportedError', 'The key format is not supported');
      if (!point) fail('DataError', 'The key is not a point of the curve');
      const u = ecUsages(a.name, type, usages);
      return () => makeEcKey(a.name, curve, type, point, scalar, type === 'public' ? true : extractable, u);
    };
    // RSA's keys: DER (`der`), and the numbers a JWK has, in this order.
    const rsaNames = ['n', 'e', 'd', 'p', 'q', 'dp', 'dq', 'qi'];
    const pack = (list) => {
      const out = new Uint8Array(list.reduce((n, b) => n + 4 + b.length, 0)), view = new DataView(out.buffer);
      let at = 0;
      for (const b of list) { view.setUint32(at, b.length); out.set(b, at + 4); at += 4 + b.length; }
      return out;
    };
    const unpack = (all) => {
      const out = [], view = new DataView(all.buffer);
      for (let at = 0; at < all.length;) { const n = view.getUint32(at); out.push(all.slice(at + 4, at + 4 + n)); at += 4 + n; }
      return out;
    };
    const rsaPublicUsages = (name) => name === 'RSA-OAEP' ? ['encrypt', 'wrapKey'] : ['verify'];
    const rsaUsages = (name, type, usages) => {
      usages = [...usages];
      if (type === 'private') return checkUsages(name, usages);
      if (usages.some((u) => !rsaPublicUsages(name).includes(u))) fail('SyntaxError', 'Cannot create a key using the specified key usages.');
      return usages;
    };
    // (`numbers` packed; null when they're no key's.)
    const makeRsaKey = (name, hash, type, numbers, extractable, usages) => {
      const der = numbers && nativeBytes('rsa-key', type, null, numbers);
      if (!der) fail('DataError', 'The key is not an RSA key');
      const [n, e] = unpack(numbers), k = Object.create(CryptoKey.prototype);
      slots.set(k, { type, extractable: !!extractable, usages: Object.freeze([...usages]), hash, der, numbers,
                     algorithm: Object.freeze({ name, modulusLength: n.length * 8 - Math.clz32(n[0]) + 24, publicExponent: e, hash: { name: hash } }) });
      return k;
    };
    const rsaJwkAlg = (name, hash) => {
      const size = hash.slice(4);
      return name === 'RSA-OAEP' ? (size === '1' ? 'RSA-OAEP' : 'RSA-OAEP-' + size) : (name === 'RSA-PSS' ? 'PS' : 'RS') + size;
    };
    const importRsa = (format, keyData, a, extractable, usages) => {
      const hash = hashOf(a);
      let type = 'public', numbers;
      if (format === 'spki') numbers = nativeBytes('rsa-numbers', type, null, bytesOf(keyData, 'importKey'));
      else if (format === 'pkcs8') { type = 'private'; numbers = nativeBytes('rsa-numbers', type, null, bytesOf(keyData, 'importKey')); }
      else if (format === 'jwk') {
        if (!keyData || typeof keyData !== 'object' || keyData.kty !== 'RSA') fail('DataError', 'The JWK "kty" member was not "RSA"');
        if (keyData.alg !== undefined && keyData.alg !== rsaJwkAlg(a.name, hash)) fail('DataError', 'The JWK "alg" member was inconsistent with that specified by the Web Crypto call');
        if (keyData.d !== undefined) type = 'private';
        numbers = pack(rsaNames.slice(0, type === 'private' ? 8 : 2).map((m) => unb64url(keyData[m], m)));
      } else fail('NotSupportedError', 'The key format is not supported');
      const u = rsaUsages(a.name, type, usages);
      const key = makeRsaKey(a.name, hash, type, numbers, type === 'public' ? true : extractable, u);
      return () => key;
    };
    const exportRsa = (format, s) => {
      if (format === 'jwk') {
        const jwk = { kty: 'RSA', alg: rsaJwkAlg(s.algorithm.name, s.hash), ext: true, key_ops: [...s.usages] };
        unpack(s.numbers).forEach((b, i) => { jwk[rsaNames[i]] = b64url(b); });
        return () => jwk;
      }
      if (format !== 'spki' && format !== 'pkcs8') fail('NotSupportedError', 'The key format is not supported');
      if ((format === 'spki') !== (s.type === 'public')) fail('InvalidAccessError', 'The key is not of the correct type');
      return () => s.der.slice().buffer;
    };
    // PSS's salt; below 0 for the older kind of signature.
    const saltOf = (a) => {
      if (a.name !== 'RSA-PSS') return -1;
      if (a.saltLength === undefined) throw new TypeError("RsaPssParams: the 'saltLength' member is required");
      return Number(a.saltLength) >>> 0;
    };
    // The shared secret's first `length` bits (all of it when null).
    const ecSecret = (a, s, length) => {
      const peer = a.public && slots.get(a.public);
      if (!peer) throw new TypeError("EcdhKeyDeriveParams: the 'public' member is not a CryptoKey");
      if (peer.type !== 'public') fail('InvalidAccessError', 'The public key is not public');
      if (peer.algorithm.name !== 'ECDH') fail('InvalidAccessError', 'The public key is not an ECDH key');
      if (peer.curve !== s.curve) fail('InvalidAccessError', 'The public key is on another curve');
      return () => {
        const secret = nativeBytes('ecdh', s.curve, s.scalar, peer.point);
        if (!secret) fail('OperationError', 'The operation failed for an operation-specific reason');
        if (length === null || length === undefined) return secret;
        if (length > secret.length * 8) fail('OperationError', 'The length is longer than the shared secret');
        const out = secret.slice(0, Math.ceil(length / 8));
        if (length % 8) out[out.length - 1] &= 0xff << (8 - length % 8);
        return out;
      };
    };
    // What a key gives to deriveBits and deriveKey: the work that has its first `length` bits.
    const derive = (a, key, usage, length) => {
      if (a.name !== 'ECDH' && !isKdf(a.name)) fail('NotSupportedError', 'Unrecognized algorithm name');
      const s = keyFor(key, a.name, usage);
      if (a.name === 'ECDH') {
        if (s.type !== 'private') fail('InvalidAccessError', 'The requested operation is not valid for the provided key');
        return ecSecret(a, s, length);
      }
      const hash = hashOf(a), salt = bytesOf(a.salt, usage), pb = a.name === 'PBKDF2';
      const info = pb ? null : bytesOf(a.info, usage), rounds = pb ? Number(a.iterations) >>> 0 : 0;
      if (pb && a.iterations === undefined) throw new TypeError("Pbkdf2Params: the 'iterations' member is required");
      if (length === null || length === undefined || length % 8) fail('OperationError', 'The length must be a multiple of 8');
      if (pb && !rounds) fail('OperationError', 'Pbkdf2Params: iterations cannot be zero');
      return () => {
        const out = native(pb ? 'pbkdf2' : 'hkdf', hash, s.raw, salt, info, null, rounds, length / 8);
        if (out === null) fail('OperationError', 'The operation failed for an operation-specific reason');
        return new Uint8Array(out);
      };
    };
    const checkUsages = (name, usages) => {
      usages = [...usages];
      for (const u of usages) if (!allowed[name] || !allowed[name].includes(u)) fail('SyntaxError', "Cannot create a key using the specified key usages.");
      if (!usages.length) fail('SyntaxError', 'Usages cannot be empty when creating a key.');
      return usages;
    };
    const keyFor = (key, name, usage) => {
      const s = key && slots.get(key);
      if (!s) throw new TypeError("parameter 2 is not of type 'CryptoKey'.");
      if (s.algorithm.name !== name || !s.usages.includes(usage)) fail('InvalidAccessError', 'The requested operation is not valid for the provided key');
      return s;
    };
    // (Each answer in a promise, and later: as the spec has the work go in parallel.)
    const later = (f) => new Promise((resolve, reject) => { queueTask(() => { try { resolve(f()); } catch (e) { reject(e); } }); });
    const now = (f) => { try { return f(); } catch (e) { return () => { throw e; }; } };
    const run = (prepare) => { const work = now(prepare); return later(work); };
    // Encrypting or decrypting (`usage`: what the key must be for): the work to do.
    const crypt = (op, usage, a, key, d) => {
        const s = keyFor(key, a.name, usage);
        if (a.name === 'RSA-OAEP') {
          const label = a.label === undefined ? null : bytesOf(a.label, op);
          return () => {
            const out = native('rsa-' + op, s.hash, s.der, d, label);
            if (out === null) fail('OperationError', 'The operation failed for an operation-specific reason');
            return out;
          };
        }
        let iv = null, extra = null, tag = 128;
        if (a.name === 'AES-CBC') { iv = bytesOf(a.iv, op); if (iv.length !== 16) fail('OperationError', 'The provided iv must be 16 bytes'); }
        else if (a.name === 'AES-CTR') {
          iv = bytesOf(a.counter, op);
          if (iv.length !== 16) fail('OperationError', 'The provided counter must be 16 bytes');
          if (!(a.length >= 1 && a.length <= 128)) fail('OperationError', 'The provided length must be between 1 and 128');
        } else {
          iv = bytesOf(a.iv, op);
          if (a.additionalData !== undefined) extra = bytesOf(a.additionalData, op);
          if (a.tagLength !== undefined) { tag = a.tagLength; if (![32, 64, 96, 104, 112, 120, 128].includes(tag)) fail('OperationError', 'The tag length is not valid'); }
        }
        return () => {
          const out = native(op, a.name, s.raw, d, iv, extra, tag);
          if (out === null) fail('OperationError', 'The operation failed for an operation-specific reason');
          return out;
        };
    };
    const aes = (op) => function (alg, key, data) { return run(() => { const a = algorithm(alg), d = bytesOf(data, op); return crypt(op, op, a, key, d); }); };
    const subtle = {
      wrapKey(format, key, wrappingKey, alg) {
        return subtle.exportKey(format, key).then((out) => run(() =>
          crypt('encrypt', 'wrapKey', algorithm(alg), wrappingKey, format === 'jwk' ? new TextEncoder().encode(JSON.stringify(out)) : new Uint8Array(out))));
      },
      unwrapKey(format, wrapped, unwrappingKey, alg, keyAlg, extractable, usages) {
        return run(() => { const d = bytesOf(wrapped, 'unwrapKey'); return crypt('decrypt', 'unwrapKey', algorithm(alg), unwrappingKey, d); }).then((out) => {
          if (format === 'jwk') { try { out = JSON.parse(new TextDecoder().decode(out)); } catch (e) { fail('DataError', 'The unwrapped key is not a JWK'); } }
          return subtle.importKey(format, out, keyAlg, extractable, usages);
        });
      },
      digest(alg, data) {
        return run(() => { const a = algorithm(alg), d = bytesOf(data, 'digest'); if (!a.name.startsWith('SHA-')) fail('NotSupportedError', 'Unrecognized algorithm name');
          return () => native('digest', a.name, null, d); });
      },
      importKey(format, keyData, alg, extractable, usages) {
        return run(() => {
          const a = algorithm(alg);
          if (a.name.startsWith('SHA-')) fail('NotSupportedError', 'Unrecognized algorithm name');
          if (isRsa(a.name)) return importRsa(format, keyData, a, extractable, usages);
          if (isEc(a.name)) return importEc(format, keyData, a, extractable, usages);
          let raw;
          if (format === 'raw') raw = bytesOf(keyData, 'importKey');
          else if (isKdf(a.name)) fail('NotSupportedError', 'The key format is not supported');
          else if (format === 'jwk') {
            if (!keyData || keyData.kty !== 'oct' || typeof keyData.k !== 'string') fail('DataError', 'The JWK is not a secret key');
            const b = atob(keyData.k.replace(/-/g, '+').replace(/_/g, '/') + '==='.slice((keyData.k.length + 3) % 4));
            raw = Uint8Array.from(b, (c) => c.charCodeAt(0));
          } else fail('NotSupportedError', 'The key format is not supported');
          if (isKdf(a.name)) {
            const u = checkUsages(a.name, usages);
            if (extractable) fail('SyntaxError', 'KDF keys must set extractable=false');
            return () => makeKey(a, raw, false, u);
          }
          if (a.name !== 'HMAC' && ![16, 24, 32].includes(raw.length)) fail('DataError', 'AES key data must be 128, 192 or 256 bits');
          const u = checkUsages(a.name, usages);
          const full = a.name === 'HMAC' ? Object.assign({}, a, { hash: hashOf(a) }) : a;
          if (a.name === 'HMAC' && !raw.length) fail('DataError', 'HMAC key data must not be empty');
          return () => makeKey(full, raw, extractable, u);
        });
      },
      generateKey(alg, extractable, usages) {
        return run(() => {
          const a = algorithm(alg);
          if (a.name.startsWith('SHA-') || isKdf(a.name)) fail('NotSupportedError', 'Unrecognized algorithm name');
          if (isRsa(a.name)) {
            usages = [...usages];
            const hash = hashOf(a), open = rsaPublicUsages(a.name), e = bytesOf(a.publicExponent, 'generateKey');
            const u = rsaUsages(a.name, 'private', usages.filter((x) => !open.includes(x)));
            return () => {
              const der = nativeBytes('rsa-generate', '', null, e, null, null, a.modulusLength);
              const all = der && nativeBytes('rsa-numbers', 'private', null, der);
              if (!all) fail('OperationError', 'The key could not be made');
              return { publicKey: makeRsaKey(a.name, hash, 'public', pack(unpack(all).slice(0, 2)), true, usages.filter((x) => open.includes(x))),
                       privateKey: makeRsaKey(a.name, hash, 'private', all, extractable, u) };
            };
          }
          if (isEc(a.name)) {
            usages = [...usages];
            const verify = a.name === 'ECDSA' && usages.includes('verify') ? ['verify'] : [];
            const curve = curveOf(a), u = ecUsages(a.name, 'private', usages.filter((x) => !verify.includes(x)));
            return () => {
              const both = nativeBytes('ec-generate', curve, null, new Uint8Array(0));
              if (!both) fail('OperationError', 'The key could not be made');
              const scalar = both.slice(0, curves[curve]), point = both.slice(curves[curve]);
              return { publicKey: makeEcKey(a.name, curve, 'public', point, null, true, verify), privateKey: makeEcKey(a.name, curve, 'private', point, scalar, extractable, u) };
            };
          }
          const full = a.name === 'HMAC' ? Object.assign({}, a, { hash: hashOf(a) }) : a;
          const bits = a.name === 'HMAC' ? (a.length || { 'SHA-1': 512, 'SHA-256': 512, 'SHA-384': 1024, 'SHA-512': 1024 }[full.hash]) : a.length;
          if (a.name !== 'HMAC' && ![128, 192, 256].includes(bits)) fail('OperationError', 'AES key length must be 128, 192 or 256 bits');
          const u = checkUsages(a.name, usages);
          return () => makeKey(full, crypto.getRandomValues(new Uint8Array(Math.ceil(bits / 8))), extractable, u);
        });
      },
      exportKey(format, key) {
        return run(() => {
          const s = key && slots.get(key);
          if (!s) throw new TypeError("parameter 2 is not of type 'CryptoKey'.");
          if (isKdf(s.algorithm.name)) fail('NotSupportedError', 'The operation is not supported for this key');
          if (!s.extractable) fail('InvalidAccessError', 'key is not extractable');
          if (isRsa(s.algorithm.name)) return exportRsa(format, s);
          if (isEc(s.algorithm.name)) {
            if (format === 'jwk') {
              const size = curves[s.curve];
              const jwk = { kty: 'EC', crv: s.curve, x: b64url(s.point.slice(1, 1 + size)), y: b64url(s.point.slice(1 + size)), ext: true, key_ops: [...s.usages] };
              if (s.type === 'private') jwk.d = b64url(s.scalar);
              return () => jwk;
            }
            if (format === 'pkcs8') {
              if (s.type !== 'private') fail('InvalidAccessError', 'Only a private key can be exported as pkcs8');
              return () => { const der = nativeBytes('ec-to-pkcs8', s.curve, null, s.scalar); if (!der) fail('OperationError', 'The key could not be exported'); return der.buffer; };
            }
            if (format === 'raw' || format === 'spki') {
              if (s.type !== 'public') fail('InvalidAccessError', 'Only a public key can be exported as ' + format);
              if (format === 'raw') return () => s.point.slice().buffer;
              return () => { const der = nativeBytes('ec-to-spki', s.curve, null, s.point); if (!der) fail('OperationError', 'The key could not be exported'); return der.buffer; };
            }
            fail('NotSupportedError', 'The key format is not supported');
          }
          if (format === 'raw') return () => s.raw.slice().buffer;
          if (format === 'jwk') {
            const k = btoa(String.fromCharCode(...s.raw)).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
            const alg = s.algorithm.name === 'HMAC' ? 'HS' + s.hash.slice(4) : 'A' + s.raw.length * 8 + s.algorithm.name.slice(4);
            return () => ({ kty: 'oct', k, alg, ext: true, key_ops: [...s.usages] });
          }
          fail('NotSupportedError', 'The key format is not supported');
        });
      },
      encrypt: aes('encrypt'),
      decrypt: aes('decrypt'),
      deriveBits(alg, key, length) {
        return run(() => {
          const secret = derive(algorithm(alg), key, 'deriveBits', length);
          return () => secret().buffer;
        });
      },
      deriveKey(alg, key, derivedKeyType, extractable, usages) {
        return run(() => {
          const a = algorithm(alg);
          const d = algorithm(derivedKeyType);
          if (d.name.startsWith('SHA-') || isEc(d.name) || isRsa(d.name)) fail('NotSupportedError', 'The derived key type is not supported');
          const full = d.name === 'HMAC' ? Object.assign({}, d, { hash: hashOf(d) }) : d;
          const bits = d.name === 'HMAC' ? (d.length || { 'SHA-1': 512, 'SHA-256': 512, 'SHA-384': 1024, 'SHA-512': 1024 }[full.hash]) : d.length;
          if (d.name !== 'HMAC' && !isKdf(d.name) && ![128, 192, 256].includes(bits)) fail('OperationError', 'AES key length must be 128, 192 or 256 bits');
          const u = checkUsages(d.name, usages);
          if (isKdf(d.name) && extractable) fail('SyntaxError', 'KDF keys must set extractable=false');
          const secret = derive(a, key, 'deriveKey', isKdf(d.name) ? null : bits);
          return () => makeKey(full, secret(), extractable, u);
        });
      },
      sign(alg, key, data) {
        return run(() => { const a = algorithm(alg), d = bytesOf(data, 'sign'); const s = keyFor(key, a.name, 'sign');
          if (isRsa(a.name)) {
            const salt = saltOf(a);
            return () => { const out = native('rsa-sign', s.hash, s.der, d, null, null, salt); if (out === null) fail('OperationError', 'The operation failed for an operation-specific reason'); return out; };
          }
          if (a.name === 'ECDSA') {
            const hash = hashOf(a);
            return () => { const out = native('ecdsa-sign', s.curve, s.scalar, d, null, null, hash); if (out === null) fail('OperationError', 'The operation failed for an operation-specific reason'); return out; };
          }
          return () => native('hmac', s.hash, s.raw, d); });
      },
      verify(alg, key, signature, data) {
        return run(() => {
          const a = algorithm(alg), sig = bytesOf(signature, 'verify'), d = bytesOf(data, 'verify');
          const s = keyFor(key, a.name, 'verify');
          if (isRsa(a.name)) { const salt = saltOf(a); return () => native('rsa-verify', s.hash, s.der, d, sig, null, salt) !== null; }
          if (a.name === 'ECDSA') { const hash = hashOf(a); return () => native('ecdsa-verify', s.curve, s.point, d, sig, null, hash) !== null; }
          return () => {
            const mac = new Uint8Array(native('hmac', s.hash, s.raw, d));
            if (mac.length !== sig.length) return false;
            let diff = 0;
            for (let i = 0; i < mac.length; i++) diff |= mac[i] ^ sig[i];
            return diff === 0;
          };
        });
      },
    };
    class SubtleCrypto { constructor() { throw new TypeError('Illegal constructor'); } get [Symbol.toStringTag]() { return 'SubtleCrypto'; } }
    for (const [k, f] of Object.entries(subtle)) Object.defineProperty(SubtleCrypto.prototype, k, { value: f, writable: true, configurable: true, enumerable: true });
    const instance = Object.create(SubtleCrypto.prototype);
    Object.defineProperty(crypto, 'subtle', { get() { return instance; }, configurable: true, enumerable: true });
    for (const [name, value] of [['CryptoKey', CryptoKey], ['SubtleCrypto', SubtleCrypto]])
      Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });
  }

  // XPath 1.0: document.evaluate, XPathEvaluator, XPathExpression and XPathResult,
  // over the tree's own links. htmx 2 builds one when it loads (htmx.org's hero
  // stayed hidden, its extensions never defined).
  if (global.document) {
    const xpathError = (m) => new DOMException(m, 'SyntaxError');
    // Attributes as nodes, one object for each (element, name): sets of them compare.
    const attrNodes = new WeakMap();
    const attrOf = (el, name) => {
      let m = attrNodes.get(el);
      if (!m) attrNodes.set(el, m = new Map());
      let a = m.get(name);
      if (!a) {
        a = (el.getAttributeNode && el.getAttributeNode(name)) || { nodeType: 2, name, localName: name, nodeName: name, ownerElement: el,
          get value() { return el.getAttribute(name); }, get nodeValue() { return el.getAttribute(name); } };
        m.set(name, a);
      }
      return a;
    };
    const isAttr = (n) => n && n.nodeType === 2;
    const attrsOf = (el) => el.nodeType === 1 && el.getAttributeNames ? el.getAttributeNames().map(n => attrOf(el, n)) : [];
    const stringOf = (n) => {
      if (isAttr(n)) return String(n.value ?? '');
      if (n.nodeType === 1 || n.nodeType === 9 || n.nodeType === 11) return n.nodeType === 9 ? (n.documentElement ? n.documentElement.textContent : '') : n.textContent;
      return String(n.nodeValue ?? n.data ?? '');
    };
    // Document order: an attribute just after its element, before the element's children.
    const order = (a, b) => {
      if (a === b) return 0;
      const ea = isAttr(a) ? a.ownerElement : a, eb = isAttr(b) ? b.ownerElement : b;
      if (ea === eb) {
        if (!isAttr(a)) return -1;
        if (!isAttr(b)) return 1;
        const names = ea.getAttributeNames();
        return names.indexOf(a.name) - names.indexOf(b.name);
      }
      const p = ea.compareDocumentPosition(eb);
      return (p & 4) ? -1 : (p & 2) ? 1 : 0;
    };
    const sorted = (nodes) => {
      const seen = new Set(), out = [];
      for (const n of nodes) if (!seen.has(n)) { seen.add(n); out.push(n); }
      return out.sort(order);
    };

    // The tokens.
    const tokenize = (s) => {
      const out = [];
      let i = 0;
      const nameStart = /[A-Za-z_À-￿]/, nameChar = /[A-Za-z0-9_.\-·À-￿]/;
      while (i < s.length) {
        const c = s[i];
        if (/\s/.test(c)) { i++; continue; }
        const two = s.substr(i, 2);
        if (['//', '::', '..', '!=', '<=', '>='].includes(two)) { out.push({ t: two }); i += 2; continue; }
        if (c === '.' && /[0-9]/.test(s[i + 1] || '')) {
          let j = i + 1; while (j < s.length && /[0-9]/.test(s[j])) j++;
          out.push({ t: 'num', v: Number(s.slice(i, j)) }); i = j; continue;
        }
        if ('()[].@,/|+-=<>*$'.includes(c)) { out.push({ t: c }); i++; continue; }
        if (c === '"' || c === "'") {
          const j = s.indexOf(c, i + 1);
          if (j < 0) throw xpathError('unterminated string in XPath');
          out.push({ t: 'str', v: s.slice(i + 1, j) }); i = j + 1; continue;
        }
        if (/[0-9]/.test(c)) {
          let j = i; while (j < s.length && /[0-9.]/.test(s[j])) j++;
          out.push({ t: 'num', v: Number(s.slice(i, j)) }); i = j; continue;
        }
        if (nameStart.test(c)) {
          let j = i + 1; while (j < s.length && nameChar.test(s[j])) j++;
          // prefix:local and prefix:* (not ::)
          if (s[j] === ':' && s[j + 1] !== ':') {
            if (s[j + 1] === '*') j += 2;
            else if (nameStart.test(s[j + 1] || '')) { j += 2; while (j < s.length && nameChar.test(s[j])) j++; }
          }
          out.push({ t: 'name', v: s.slice(i, j) }); i = j; continue;
        }
        throw xpathError('unexpected character in XPath: ' + c);
      }
      // `*` and and/or/div/mod are operators after something that ends an operand.
      for (let k = 0; k < out.length; k++) {
        const prev = out[k - 1];
        const operand = prev && !['@', '::', '(', '[', ',', '/', '//', '|', '+', '-', '=', '!=', '<', '<=', '>', '>=', 'op'].includes(prev.t);
        if (!operand) continue;
        if (out[k].t === '*') out[k] = { t: 'op', v: '*' };
        else if (out[k].t === 'name' && ['and', 'or', 'div', 'mod'].includes(out[k].v)) out[k] = { t: 'op', v: out[k].v };
      }
      return out;
    };

    const toBool = (v) => Array.isArray(v) ? v.length > 0 : typeof v === 'string' ? v.length > 0 : typeof v === 'number' ? v !== 0 && !Number.isNaN(v) : !!v;
    const toStr = (v) => {
      if (Array.isArray(v)) return v.length ? stringOf(v[0]) : '';
      if (typeof v === 'number') {
        if (Number.isNaN(v)) return 'NaN';
        if (v === Infinity) return 'Infinity';
        if (v === -Infinity) return '-Infinity';
        if (Object.is(v, -0)) return '0';
        return Number.isInteger(v) ? String(v) : String(v).includes('e') ? v.toFixed(20).replace(/\.?0+$/, '') : String(v);
      }
      return typeof v === 'boolean' ? String(v) : v;
    };
    const toNum = (v) => {
      if (typeof v === 'number') return v;
      if (typeof v === 'boolean') return v ? 1 : 0;
      const s = toStr(v).trim();
      return /^-?(\d+(\.\d*)?|\.\d+)$/.test(s) ? Number(s) : NaN;
    };
    const compare = (op, a, b) => {
      const test = (x, y) => {
        switch (op) {
          case '=': return x === y;
          case '!=': return x !== y;
          case '<': return x < y;
          case '<=': return x <= y;
          case '>': return x > y;
          default: return x >= y;
        }
      };
      const relational = op !== '=' && op !== '!=';
      if (Array.isArray(a) && Array.isArray(b))
        return a.some(x => { const sx = stringOf(x); return b.some(y => relational ? test(toNum(sx), toNum(stringOf(y))) : test(sx, stringOf(y))); });
      if (Array.isArray(a) || Array.isArray(b)) {
        const set = Array.isArray(a) ? a : b, other = Array.isArray(a) ? b : a, flip = !Array.isArray(a);
        return set.some(n => {
          const s = stringOf(n);
          let x, y;
          if (typeof other === 'number' || relational) { x = toNum(s); y = toNum(other); }
          else if (typeof other === 'boolean') { x = toBool([n]); y = other; }
          else { x = s; y = other; }
          return flip ? test(y, x) : test(x, y);
        });
      }
      if (!relational) {
        if (typeof a === 'boolean' || typeof b === 'boolean') return test(toBool(a), toBool(b));
        if (typeof a === 'number' || typeof b === 'number') return test(toNum(a), toNum(b));
        return test(toStr(a), toStr(b));
      }
      return test(toNum(a), toNum(b));
    };

    // The axes, each in its own direction (reverse ones nearest first).
    const children = (n) => { const out = []; for (let c = n.firstChild; c; c = c.nextSibling) out.push(c); return out; };
    const descendants = (n, out) => { for (let c = n.firstChild; c; c = c.nextSibling) { out.push(c); descendants(c, out); } return out; };
    const parentOf = (n) => isAttr(n) ? n.ownerElement : n.parentNode;
    const axes = {
      'child': (n) => isAttr(n) ? [] : children(n),
      'descendant': (n) => isAttr(n) ? [] : descendants(n, []),
      'descendant-or-self': (n) => isAttr(n) ? [n] : descendants(n, [n]),
      'self': (n) => [n],
      'parent': (n) => { const p = parentOf(n); return p ? [p] : []; },
      'ancestor': (n) => { const out = []; for (let p = parentOf(n); p; p = p.parentNode) out.push(p); return out; },
      'ancestor-or-self': (n) => { const out = [n]; for (let p = parentOf(n); p; p = p.parentNode) out.push(p); return out; },
      'following-sibling': (n) => { const out = []; if (!isAttr(n)) for (let s = n.nextSibling; s; s = s.nextSibling) out.push(s); return out; },
      'preceding-sibling': (n) => { const out = []; if (!isAttr(n)) for (let s = n.previousSibling; s; s = s.previousSibling) out.push(s); return out; },
      'following': (n) => {
        const out = [];
        let m = isAttr(n) ? n.ownerElement : n;
        if (isAttr(n)) descendants(m, out);
        for (; m; m = m.parentNode) for (let s = m.nextSibling; s; s = s.nextSibling) { out.push(s); descendants(s, out); }
        return out;
      },
      'preceding': (n) => {
        const out = [];
        const ancestors = new Set();
        let m = isAttr(n) ? n.ownerElement : n;
        for (let p = m.parentNode; p; p = p.parentNode) ancestors.add(p);
        const root = (() => { let r = m; while (r.parentNode) r = r.parentNode; return r; })();
        for (const d of descendants(root, [])) {
          if (d === m) break;
          if (!ancestors.has(d)) out.push(d);
        }
        return out.reverse();
      },
      'attribute': (n) => attrsOf(n),
      'namespace': () => [],
    };
    const reverseAxis = new Set(['ancestor', 'ancestor-or-self', 'preceding', 'preceding-sibling']);

    const nodeTest = (axis, test) => {
      if (test.type) {
        switch (test.type) {
          case 'node': return () => true;
          case 'text': return (n) => n.nodeType === 3 || n.nodeType === 4;
          case 'comment': return (n) => n.nodeType === 8;
          default: return (n) => n.nodeType === 7 && (test.arg === undefined || n.nodeName === test.arg);
        }
      }
      const principal = axis === 'attribute' ? 2 : 1;
      if (test.name === '*' || test.name.endsWith(':*')) return (n) => n.nodeType === principal;
      const local = test.name.includes(':') ? test.name.slice(test.name.indexOf(':') + 1) : test.name;
      const lower = local.toLowerCase();
      return (n) => {
        if (n.nodeType !== principal) return false;
        const name = n.localName || n.nodeName || '';
        // An HTML document's elements by name in any case, as browsers match them.
        return principal === 1 && (n.namespaceURI === 'http://www.w3.org/1999/xhtml' || !n.namespaceURI) ? name.toLowerCase() === lower : name === local;
      };
    };

    const applyPredicates = (nodes, predicates, env) => {
      for (const pred of predicates) {
        const kept = [];
        nodes.forEach((n, i) => {
          const v = pred({ node: n, pos: i + 1, size: nodes.length, env });
          if (typeof v === 'number' ? v === i + 1 : toBool(v)) kept.push(n);
        });
        nodes = kept;
      }
      return nodes;
    };

    const functions = {
      'last': (c) => c.size,
      'position': (c) => c.pos,
      'count': (c, s) => { if (!Array.isArray(s)) throw new TypeError('count() needs a node-set'); return s.length; },
      'id': (c, v) => {
        const doc = c.node.nodeType === 9 ? c.node : c.node.ownerDocument || (c.node.ownerElement && c.node.ownerElement.ownerDocument);
        const ids = Array.isArray(v) ? v.flatMap(n => stringOf(n).split(/\s+/)) : toStr(v).split(/\s+/);
        return sorted(ids.filter(Boolean).map(id => doc && doc.getElementById(id)).filter(Boolean));
      },
      'local-name': (c, s) => { const n = s === undefined ? c.node : s[0]; return n ? (n.localName || (n.nodeType === 7 ? n.nodeName : '')) : ''; },
      'namespace-uri': (c, s) => { const n = s === undefined ? c.node : s[0]; return n && n.namespaceURI || ''; },
      'name': (c, s) => {
        const n = s === undefined ? c.node : s[0];
        if (!n) return '';
        if (isAttr(n)) return n.name;
        if (n.nodeType === 1) return n.namespaceURI === 'http://www.w3.org/1999/xhtml' ? n.localName : n.nodeName;
        return n.nodeType === 7 ? n.nodeName : '';
      },
      'string': (c, v) => v === undefined ? stringOf(c.node) : toStr(v),
      'concat': (c, ...v) => v.map(toStr).join(''),
      'starts-with': (c, a, b) => toStr(a).startsWith(toStr(b)),
      'contains': (c, a, b) => toStr(a).includes(toStr(b)),
      'substring-before': (c, a, b) => { const s = toStr(a), i = s.indexOf(toStr(b)); return i < 0 ? '' : s.slice(0, i); },
      'substring-after': (c, a, b) => { const s = toStr(a), t = toStr(b), i = s.indexOf(t); return i < 0 ? '' : s.slice(i + t.length); },
      'substring': (c, a, b, l) => {
        const s = toStr(a), start = Math.round(toNum(b));
        const end = l === undefined ? Infinity : start + Math.round(toNum(l));
        let out = '';
        for (let i = 1; i <= s.length; i++) if (i >= start && i < end) out += s[i - 1];
        return out;
      },
      'string-length': (c, a) => (a === undefined ? stringOf(c.node) : toStr(a)).length,
      'normalize-space': (c, a) => (a === undefined ? stringOf(c.node) : toStr(a)).replace(/[\x20\t\r\n]+/g, ' ').trim(),
      'translate': (c, a, b, d) => {
        const from = toStr(b), to = toStr(d);
        let out = '';
        for (const ch of toStr(a)) { const i = from.indexOf(ch); out += i < 0 ? ch : (to[i] ?? ''); }
        return out;
      },
      'boolean': (c, v) => toBool(v),
      'not': (c, v) => !toBool(v),
      'true': () => true,
      'false': () => false,
      'lang': (c, v) => {
        const want = toStr(v).toLowerCase();
        for (let n = isAttr(c.node) ? c.node.ownerElement : c.node; n; n = n.parentNode)
          // (xml:lang only, as Chromium reads it: an HTML lang attribute isn't one.)
          if (n.nodeType === 1 && n.hasAttribute('xml:lang')) {
            const l = n.getAttribute('xml:lang').toLowerCase();
            return l === want || l.startsWith(want + '-');
          }
        return false;
      },
      'number': (c, v) => toNum(v === undefined ? [c.node] : v),
      'sum': (c, s) => { if (!Array.isArray(s)) throw new TypeError('sum() needs a node-set'); return s.reduce((t, n) => t + toNum(stringOf(n)), 0); },
      'floor': (c, v) => Math.floor(toNum(v)),
      'ceiling': (c, v) => Math.ceil(toNum(v)),
      'round': (c, v) => { const x = toNum(v); return Number.isFinite(x) ? Math.floor(x + 0.5) : x; },
    };

    // A parser to closures of a context: { node, pos, size, env }.
    const compile = (source, resolver) => {
      const tk = tokenize(String(source));
      let p = 0;
      const peek = (o = 0) => tk[p + o];
      const is = (t, v) => { const x = tk[p]; return x && x.t === t && (v === undefined || x.v === v); };
      const take = (t, v) => { if (!is(t, v)) throw xpathError('bad XPath: ' + source); return tk[p++]; };
      const nodeTypes = ['node', 'text', 'comment', 'processing-instruction'];

      const expr = () => orExpr();
      const binary = (next, ops) => () => {
        let left = next();
        while (is('op') && ops.includes(peek().v) || ops.includes(peek() && peek().t)) {
          const op = tk[p].t === 'op' ? tk[p].v : tk[p].t;
          p++;
          const l = left, r = next();
          left = combine(op, l, r);
        }
        return left;
      };
      const combine = (op, l, r) => {
        switch (op) {
          case 'or': return (c) => toBool(l(c)) || toBool(r(c));
          case 'and': return (c) => toBool(l(c)) && toBool(r(c));
          case '+': return (c) => toNum(l(c)) + toNum(r(c));
          case '-': return (c) => toNum(l(c)) - toNum(r(c));
          case '*': return (c) => toNum(l(c)) * toNum(r(c));
          case 'div': return (c) => toNum(l(c)) / toNum(r(c));
          case 'mod': return (c) => toNum(l(c)) % toNum(r(c));
          default: return (c) => compare(op, l(c), r(c));
        }
      };
      const unary = () => {
        if (is('-')) { p++; const e = unary(); return (c) => -toNum(e(c)); }
        return union();
      };
      const multiplicative = binary(unary, ['*', 'div', 'mod']);
      const additive = binary(multiplicative, ['+', '-']);
      const relational = binary(additive, ['<', '<=', '>', '>=']);
      const equality = binary(relational, ['=', '!=']);
      const andExpr = binary(equality, ['and']);
      const orExpr = binary(andExpr, ['or']);

      const union = () => {
        let left = pathExpr();
        while (is('|')) {
          p++;
          const l = left, r = pathExpr();
          left = (c) => {
            const a = l(c), b = r(c);
            if (!Array.isArray(a) || !Array.isArray(b)) throw new TypeError('| needs node-sets');
            return sorted(a.concat(b));
          };
        }
        return left;
      };
      const startsLocation = () => {
        const t = peek();
        if (!t) return false;
        if (['/', '//', '.', '..', '@', '*'].includes(t.t)) return true;
        if (t.t !== 'name') return false;
        const next = peek(1);
        if (next && next.t === '::') return true;
        if (next && next.t === '(') return nodeTypes.includes(t.v);
        return true;
      };
      const pathExpr = () => {
        if (startsLocation()) return locationPath();
        let e = primary();
        const preds = predicates();
        if (preds.length) {
          const base = e;
          e = (c) => {
            const v = base(c);
            if (!Array.isArray(v)) throw new TypeError('a predicate needs a node-set');
            return applyPredicates(v, preds, c.env);
          };
        }
        if (is('/') || is('//')) {
          const deep = tk[p++].t === '//';
          const steps = relativeSteps();
          const base = e;
          e = (c) => {
            const v = base(c);
            if (!Array.isArray(v)) throw new TypeError('a path needs a node-set');
            return runSteps(deep ? [descendantOrSelf, ...steps] : steps, v, c.env);
          };
        }
        return e;
      };
      const primary = () => {
        const t = peek();
        if (!t) throw xpathError('bad XPath: ' + source);
        if (t.t === '$') {
          p++;
          const name = take('name').v;
          return () => { throw new DOMException('XPath variables are not supported: $' + name, 'NamespaceError'); };
        }
        if (t.t === '(') { p++; const e = expr(); take(')'); return e; }
        if (t.t === 'str') { p++; return () => t.v; }
        if (t.t === 'num') { p++; return () => t.v; }
        if (t.t === 'name' && peek(1) && peek(1).t === '(') {
          p += 2;
          const f = functions[t.v];
          if (!f) throw xpathError('unknown XPath function: ' + t.v);
          const args = [];
          if (!is(')')) { args.push(expr()); while (is(',')) { p++; args.push(expr()); } }
          take(')');
          return (c) => f(c, ...args.map(a => a(c)));
        }
        throw xpathError('bad XPath: ' + source);
      };
      const predicates = () => {
        const out = [];
        while (is('[')) { p++; out.push(expr()); take(']'); }
        return out;
      };
      const descendantOrSelf = { axis: 'descendant-or-self', test: () => true, predicates: [] };
      const step = () => {
        if (is('.')) { p++; return { axis: 'self', test: () => true, predicates: [] }; }
        if (is('..')) { p++; return { axis: 'parent', test: () => true, predicates: [] }; }
        let axis = 'child';
        if (is('@')) { p++; axis = 'attribute'; }
        else if (is('name') && peek(1) && peek(1).t === '::') {
          axis = tk[p].v;
          if (!axes[axis]) throw xpathError('unknown XPath axis: ' + axis);
          p += 2;
        }
        let test;
        if (is('*') || is('op', '*')) { p++; test = { name: '*' }; }
        else if (is('name') && nodeTypes.includes(peek().v) && peek(1) && peek(1).t === '(') {
          const type = tk[p].v;
          p += 2;
          let arg;
          if (type === 'processing-instruction' && is('str')) arg = tk[p++].v;
          take(')');
          test = { type: type === 'processing-instruction' ? 'pi' : type, arg };
        } else test = { name: take('name').v };
        return { axis, test: nodeTest(axis, test), predicates: predicates() };
      };
      const relativeSteps = () => {
        const steps = [step()];
        while (is('/') || is('//')) {
          if (tk[p++].t === '//') steps.push(descendantOrSelf);
          steps.push(step());
        }
        return steps;
      };
      const rootOf = (n) => {
        let r = isAttr(n) ? n.ownerElement : n;
        while (r.parentNode) r = r.parentNode;
        return r;
      };
      const locationPath = () => {
        let absolute = false, steps = [];
        if (is('/')) {
          p++;
          absolute = true;
          if (startsStep()) steps = relativeSteps();
        } else if (is('//')) {
          p++;
          absolute = true;
          steps = [descendantOrSelf, ...relativeSteps()];
        } else steps = relativeSteps();
        return (c) => runSteps(steps, [absolute ? rootOf(c.node) : c.node], c.env);
      };
      const startsStep = () => {
        const t = peek();
        return t && (['.', '..', '@', '*', 'name'].includes(t.t) || (t.t === 'op' && t.v === '*'));
      };
      const runSteps = (steps, nodes, env) => {
        for (const s of steps) {
          const out = [];
          for (const n of nodes) {
            let found = axes[s.axis](n).filter(s.test);
            if (s.predicates.length) {
              found = applyPredicates(found, s.predicates, env);
            }
            for (const f of found) out.push(f);
          }
          // (One context node and a forward axis: already in document order.)
          nodes = nodes.length > 1 || reverseAxis.has(s.axis) ? sorted(out) : out;
        }
        return nodes;
      };

      const root = expr();
      if (p < tk.length) throw xpathError('bad XPath: ' + source);
      return root;
    };

    const TYPES = {
      ANY_TYPE: 0, NUMBER_TYPE: 1, STRING_TYPE: 2, BOOLEAN_TYPE: 3, UNORDERED_NODE_ITERATOR_TYPE: 4,
      ORDERED_NODE_ITERATOR_TYPE: 5, UNORDERED_NODE_SNAPSHOT_TYPE: 6, ORDERED_NODE_SNAPSHOT_TYPE: 7,
      ANY_UNORDERED_NODE_TYPE: 8, FIRST_ORDERED_NODE_TYPE: 9,
    };
    const resultState = Symbol('xpathResult');
    class XPathResult {
      constructor() { throw new TypeError('Illegal constructor'); }
      get resultType() { return this[resultState].type; }
      get numberValue() { return this._want(1, 'numberValue').value; }
      get stringValue() { return this._want(2, 'stringValue').value; }
      get booleanValue() { return this._want(3, 'booleanValue').value; }
      get singleNodeValue() {
        const s = this[resultState];
        if (s.type !== 8 && s.type !== 9) throw new TypeError('the result is not a single node');
        return s.nodes[0] || null;
      }
      get snapshotLength() {
        const s = this[resultState];
        if (s.type !== 6 && s.type !== 7) throw new TypeError('the result is not a snapshot');
        return s.nodes.length;
      }
      snapshotItem(i) {
        const s = this[resultState];
        if (s.type !== 6 && s.type !== 7) throw new TypeError('the result is not a snapshot');
        return s.nodes[i] || null;
      }
      get invalidIteratorState() { return false; }
      iterateNext() {
        const s = this[resultState];
        if (s.type !== 4 && s.type !== 5) throw new TypeError('the result is not an iterator');
        return s.nodes[s.next++] || null;
      }
      _want(type, what) {
        const s = this[resultState];
        if (s.type !== type) throw new TypeError('the result has no ' + what);
        return s;
      }
      get [Symbol.toStringTag]() { return 'XPathResult'; }
    }
    for (const [k, v] of Object.entries(TYPES)) { XPathResult[k] = v; XPathResult.prototype[k] = v; }
    const makeResult = (value, type) => {
      type = Number(type) || 0;
      if (type === 0) type = Array.isArray(value) ? 4 : typeof value === 'number' ? 1 : typeof value === 'string' ? 2 : 3;
      const r = Object.create(XPathResult.prototype);
      const s = { type, next: 0 };
      if (type === 1) s.value = toNum(value);
      else if (type === 2) s.value = toStr(value);
      else if (type === 3) s.value = toBool(value);
      else {
        if (!Array.isArray(value)) throw new TypeError('the XPath result is not a node-set');
        s.nodes = value;
      }
      r[resultState] = s;
      return r;
    };
    const exprState = Symbol('xpathExpression');
    class XPathExpression {
      constructor() { throw new TypeError('Illegal constructor'); }
      evaluate(contextNode, type = 0, result = null) {
        if (!contextNode || typeof contextNode.nodeType !== 'number') throw new TypeError('XPath needs a context node');
        return makeResult(this[exprState]({ node: contextNode, pos: 1, size: 1, env: null }), type);
      }
      get [Symbol.toStringTag]() { return 'XPathExpression'; }
    }
    const createExpression = (source, resolver) => {
      const e = Object.create(XPathExpression.prototype);
      e[exprState] = compile(source, resolver);
      return e;
    };
    class XPathEvaluator {
      createExpression(source, resolver = null) { return createExpression(source, resolver); }
      createNSResolver(node) { return node; }
      evaluate(source, contextNode, resolver = null, type = 0, result = null) {
        return createExpression(source, resolver).evaluate(contextNode, type, result);
      }
      get [Symbol.toStringTag]() { return 'XPathEvaluator'; }
    }
    const docProto = Object.getPrototypeOf(global.document);
    for (const name of ['createExpression', 'createNSResolver', 'evaluate'])
      if (!docProto[name])
        Object.defineProperty(docProto, name, { value: XPathEvaluator.prototype[name], writable: true, configurable: true });
    for (const [name, value] of [['XPathResult', XPathResult], ['XPathExpression', XPathExpression], ['XPathEvaluator', XPathEvaluator]])
      if (typeof global[name] !== 'function') Object.defineProperty(global, name, { value, writable: true, configurable: true });
  }
  // HTMLScriptElement.supports: the script types run here (remix.run's import-map
  // polyfill gave up without it, and the page with it).
  if (typeof HTMLScriptElement === 'function' && !HTMLScriptElement.supports)
    Object.defineProperty(HTMLScriptElement, 'supports', {
      value: function supports(type) { return ['classic', 'module', 'importmap'].includes(String(type)); },
      writable: true, configurable: true,
    });

  // ── The interfaces' members, where a browser has them: on the prototypes ──
  // (Consent scripts take methods and getters from there before a page can change them:
  // pytorch.org's notice never came up.)
  const define = (proto, name, get, set) => Object.defineProperty(proto, name, { get, set, configurable: true, enumerable: true });
  const methodsOn = (proto, methods) => {
    for (const k of Object.keys(methods)) Object.defineProperty(proto, k, { value: methods[k], writable: true, configurable: true, enumerable: true });
  };
  const illegal = (name) => ({ [name]: function () { throw new TypeError('Illegal constructor'); } })[name];
  const globalType = (name, value) => Object.defineProperty(global, name, { value, writable: true, configurable: true, enumerable: false });

  // Events: an event's values are its own; these are what it has when it wasn't given them.
  if (typeof Event === 'function') {
    const slot = (proto, name, otherwise) => define(proto, name, function () {
      const d = Object.getOwnPropertyDescriptor(this, name);
      if (d && 'value' in d) return d.value;
      return typeof otherwise === 'function' ? otherwise.call(this) : otherwise;
    });
    const slots = (type, values) => { for (const k of Object.keys(values)) slot(global[type].prototype, k, values[k]); };
    const constants = (type, values) => {
      for (const k of Object.keys(values))
        for (const o of [global[type], global[type].prototype]) Object.defineProperty(o, k, { value: values[k], enumerable: true });
    };
    for (const name of ['Event', 'CustomEvent', 'UIEvent', 'MouseEvent', 'KeyboardEvent', 'FocusEvent', 'InputEvent', 'CompositionEvent', 'TouchEvent',
                        'PointerEvent', 'WheelEvent', 'DragEvent', 'PromiseRejectionEvent', 'ErrorEvent', 'MessageEvent', 'ProgressEvent', 'PopStateEvent',
                        'HashChangeEvent', 'StorageEvent', 'TransitionEvent', 'AnimationEvent', 'SubmitEvent', 'ClipboardEvent', 'PageTransitionEvent',
                        'BeforeUnloadEvent', 'ToggleEvent', 'FormDataEvent', 'SecurityPolicyViolationEvent'])
      Object.defineProperty(global[name].prototype, Symbol.toStringTag, { value: name, configurable: true });
    slots('Event', { type: '', target: null, currentTarget: null, eventPhase: 0, bubbles: false, cancelable: false, defaultPrevented: false,
                     composed: false, timeStamp: 0, srcElement() { return this.target; } });
    define(Event.prototype, 'returnValue', function () { return !this.defaultPrevented; }, function (v) { if (!v) this.preventDefault(); });
    const stopped = new WeakSet();
    define(Event.prototype, 'cancelBubble', function () { return stopped.has(this); },
           function (v) { if (v) { stopped.add(this); this.stopPropagation(); } });
    constants('Event', { NONE: 0, CAPTURING_PHASE: 1, AT_TARGET: 2, BUBBLING_PHASE: 3 });
    slots('CustomEvent', { detail: null });
    const modifiers = { ctrlKey: false, shiftKey: false, altKey: false, metaKey: false };
    const getModifierState = function getModifierState(key) {
      return !!({ Control: this.ctrlKey, Shift: this.shiftKey, Alt: this.altKey, Meta: this.metaKey })[String(key)];
    };
    slots('UIEvent', { view: null, detail: 0, sourceCapabilities: null, which: 0 });
    const inTarget = (e, side, at) => {
      const t = e.target;
      return t && typeof t.getBoundingClientRect === 'function' ? at - t.getBoundingClientRect()[side] : at;
    };
    slots('MouseEvent', { screenX: 0, screenY: 0, clientX: 0, clientY: 0, ...modifiers, button: 0, buttons: 0, relatedTarget: null,
                          pageX() { return this.clientX + (global.scrollX || 0); }, pageY() { return this.clientY + (global.scrollY || 0); },
                          x() { return this.clientX; }, y() { return this.clientY; }, movementX: 0, movementY: 0,
                          offsetX() { return inTarget(this, 'left', this.clientX); }, offsetY() { return inTarget(this, 'top', this.clientY); },
                          layerX() { return this.pageX; }, layerY() { return this.pageY; },
                          which() { return this.type === 'mousemove' && !this.buttons ? 0 : this.button + 1; },
                          fromElement() { return /(over|enter)$/.test(this.type) ? this.relatedTarget : this.target; },
                          toElement() { return /(out|leave)$/.test(this.type) ? this.relatedTarget : this.target; } });
    methodsOn(MouseEvent.prototype, { getModifierState });
    // A drag goes on being told to the element it began on (three.js's and the maps' controls).
    const capture = global.__xwebCapture;
    const mouse = (id, what) => { if (Number(id) !== 1) throw domException(`Failed to execute '${what}' on 'Element': No active pointer with the given id is found.`, 'NotFoundError'); };
    methodsOn(Element.prototype, {
      setPointerCapture(pointerId) {
        mouse(pointerId, 'setPointerCapture');
        if (!capture(this, true)) throw domException("Failed to execute 'setPointerCapture' on 'Element': InvalidStateError", 'InvalidStateError');
      },
      releasePointerCapture(pointerId) { mouse(pointerId, 'releasePointerCapture'); capture(this, false); },
      hasPointerCapture(pointerId) { return Number(pointerId) === 1 && capture(this); },
    });
    slots('PointerEvent', { pointerId: 0, width: 1, height: 1, pressure: 0, tangentialPressure: 0, tiltX: 0, tiltY: 0, twist: 0,
                            altitudeAngle: Math.PI / 2, azimuthAngle: 0, pointerType: '', isPrimary: false });
    methodsOn(PointerEvent.prototype, { getCoalescedEvents() { return this.isTrusted ? [this] : []; }, getPredictedEvents() { return []; } });
    slots('WheelEvent', { deltaX: 0, deltaY: 0, deltaZ: 0, deltaMode: 0, wheelDeltaX() { return Math.round(-1.2 * this.deltaX) || 0; },
                          wheelDeltaY() { return Math.round(-1.2 * this.deltaY) || 0; }, wheelDelta() { return this.wheelDeltaY || this.wheelDeltaX; } });
    constants('WheelEvent', { DOM_DELTA_PIXEL: 0, DOM_DELTA_LINE: 1, DOM_DELTA_PAGE: 2 });
    slots('DragEvent', { dataTransfer: null });
    slots('KeyboardEvent', { key: '', code: '', location: 0, ...modifiers, repeat: false, isComposing: false, charCode: 0, keyCode: 0,
                             which() { return this.keyCode || this.charCode; } });
    methodsOn(KeyboardEvent.prototype, { getModifierState });
    constants('KeyboardEvent', { DOM_KEY_LOCATION_STANDARD: 0, DOM_KEY_LOCATION_LEFT: 1, DOM_KEY_LOCATION_RIGHT: 2, DOM_KEY_LOCATION_NUMPAD: 3 });
    slots('FocusEvent', { relatedTarget: null });
    slots('InputEvent', { data: null, isComposing: false, inputType: '', dataTransfer: null });
    methodsOn(InputEvent.prototype, { getTargetRanges() { return []; } });
    slots('CompositionEvent', { data: '' });
    slots('TouchEvent', { touches() { return []; }, targetTouches() { return []; }, changedTouches() { return []; }, ...modifiers });
    slots('ErrorEvent', { message: '', filename: '', lineno: 0, colno: 0, error: null });
    slots('MessageEvent', { data: null, origin: '', lastEventId: '', source: null, ports() { return []; } });
    slots('ProgressEvent', { lengthComputable: false, loaded: 0, total: 0 });
    slots('PromiseRejectionEvent', { promise: undefined, reason: undefined });
    slots('PopStateEvent', { state: null, hasUAVisualTransition: false });
    slots('HashChangeEvent', { oldURL: '', newURL: '' });
    slots('StorageEvent', { key: null, oldValue: null, newValue: null, url: '', storageArea: null });
    slots('TransitionEvent', { propertyName: '', elapsedTime: 0, pseudoElement: '' });
    slots('AnimationEvent', { animationName: '', elapsedTime: 0, pseudoElement: '' });
    slots('SubmitEvent', { submitter: null });
    slots('ClipboardEvent', { clipboardData: null });
    slots('PageTransitionEvent', { persisted: false });
    slots('ToggleEvent', { oldState: '', newState: '' });
    slots('FormDataEvent', { formData: null });
    slots('SecurityPolicyViolationEvent', { documentURI: '', referrer: '', blockedURI: '', effectiveDirective: '', violatedDirective: '',
                                            originalPolicy: '', disposition: 'enforce', sourceFile: '', sample: '', statusCode: 0, lineNumber: 0, columnNumber: 0 });
  }

  const filesOf = global.__xwebFiles;
  delete global.__xwebFiles;
  const caretOf = global.__xwebCaret, rectProto = global.__xwebRectProto;
  delete global.__xwebCaret;
  delete global.__xwebRectProto;

  // DOMRect: what getBoundingClientRect gives, too.
  if (rectProto && typeof global.DOMRect !== 'function') {
    const own = (o, x, y, w, h) => {
      [['x', x], ['y', y], ['width', w], ['height', h]].forEach(([k, v]) =>
        Object.defineProperty(o, k, { value: v === undefined ? 0 : Number(v), writable: true, configurable: true, enumerable: true }));
      return o;
    };
    function DOMRectReadOnly(x, y, width, height) {
      if (!new.target) throw new TypeError("Constructor DOMRectReadOnly requires 'new'");
      return own(Object.create(new.target.prototype), x, y, width, height);
    }
    function DOMRect(x, y, width, height) {
      if (!new.target) throw new TypeError("Constructor DOMRect requires 'new'");
      return own(Object.create(new.target.prototype), x, y, width, height);
    }
    const R = DOMRectReadOnly.prototype;
    for (const k of ['x', 'y', 'width', 'height']) define(R, k, function () { return Object.getOwnPropertyDescriptor(this, k)?.value ?? 0; });
    define(R, 'left', function () { return Math.min(this.x, this.x + this.width); });
    define(R, 'right', function () { return Math.max(this.x, this.x + this.width); });
    define(R, 'top', function () { return Math.min(this.y, this.y + this.height); });
    define(R, 'bottom', function () { return Math.max(this.y, this.y + this.height); });
    methodsOn(R, { toJSON() {
      const { x, y, width, height, top, right, bottom, left } = this;
      return { x, y, width, height, top, right, bottom, left };
    } });
    Object.setPrototypeOf(rectProto, R);
    Object.defineProperty(DOMRect, 'prototype', { value: rectProto, writable: false });
    Object.defineProperty(rectProto, 'constructor', { value: DOMRect, writable: true, configurable: true });
    Object.setPrototypeOf(DOMRect, DOMRectReadOnly);
    for (const C of [DOMRectReadOnly, DOMRect]) {
      C.fromRect = (r = {}) => new C(r.x, r.y, r.width, r.height);
      Object.defineProperty(C.prototype, Symbol.toStringTag, { value: C.name, configurable: true });
      globalType(C.name, C);
    }
  }

  if (typeof HTMLElement === 'function') {
    const protoOf = (name) => (typeof global[name] === 'function' ? global[name].prototype : null);
    // Attributes as properties. Each kind: how it's read, and written.
    const integer = (v) => { const m = /^[ \t\n\f\r]*([+-]?\d+)/.exec(v ?? ''); return m ? Number(m[1]) : NaN; };
    const kinds = {
      text: (a) => [function () { return this.getAttribute(a) ?? ''; }, function (v) { this.setAttribute(a, v === null && a === 'bgcolor' ? '' : String(v)); }],
      flag: (a) => [function () { return this.hasAttribute(a); }, function (v) { this.toggleAttribute(a, !!v); }],
      link: (a) => [function () {
        const v = this.getAttribute(a);
        if (v === null) return '';
        try { return new URL(v, this.ownerDocument.baseURI).href; } catch (e) { return v; }
      }, function (v) { this.setAttribute(a, String(v)); }],
      int: (a, otherwise) => [function () { const n = integer(this.getAttribute(a)); return Number.isNaN(n) ? otherwise : n; },
                              function (v) { this.setAttribute(a, String(v | 0)); }],
      count: (a, otherwise, least = 0) => [function () { const n = integer(this.getAttribute(a)); return n >= least ? n : otherwise; },
        function (v) { v = v >>> 0; if (least === 1 && v === 0) throw new DOMException('The value provided is 0, which is an invalid size.', 'IndexSizeError'); this.setAttribute(a, String(v)); }],
      limit: (a) => [function () { const n = integer(this.getAttribute(a)); return n >= 0 ? n : -1; },
        function (v) { v = v | 0; if (v < 0) throw new DOMException('The value provided (' + v + ') is negative.', 'IndexSizeError'); this.setAttribute(a, String(v)); }],
      oneOf: (a, otherwise, ...values) => [function () {
        const v = (this.getAttribute(a) ?? '').toLowerCase();
        return values.includes(v) ? v : otherwise;
      }, function (v) { this.setAttribute(a, String(v)); }],
    };
    // Names are the attribute's, in the property's case, unless given as property:attribute.
    const reflect = (names, kind, list, ...more) => {
      for (const name of names.split(' ')) {
        const proto = protoOf('HTML' + name + 'Element');
        if (!proto) continue;
        for (const entry of list.split(' ')) {
          const [prop, attr = prop.toLowerCase()] = entry.split(':');
          if (Object.getOwnPropertyDescriptor(proto, prop)) continue;
          define(proto, prop, ...kinds[kind](attr, ...more));
        }
      }
    };
    const encodings = ['application/x-www-form-urlencoded', 'multipart/form-data', 'text/plain'];
    reflect('Form', 'oneOf', 'enctype encoding:enctype', encodings[0], ...encodings);
    reflect('Form', 'oneOf', 'method', 'get', 'get', 'post', 'dialog');
    reflect('Form', 'text', 'acceptCharset:accept-charset');
    reflect('Form', 'flag', 'noValidate');
    reflect('Input Button', 'text', 'formTarget');
    reflect('Input Button', 'flag', 'formNoValidate');
    reflect('Input Button', 'oneOf', 'formMethod', '', 'get', 'post', 'dialog');
    reflect('Input Button', 'oneOf', 'formEnctype', '', ...encodings);
    for (const p of [protoOf('HTMLInputElement'), protoOf('HTMLButtonElement')])
      define(p, 'formAction', function () { return new URL(this.getAttribute('formaction') || this.ownerDocument.URL, this.ownerDocument.baseURI).href; },
             function (v) { this.setAttribute('formaction', String(v)); });
    reflect('Input', 'text', 'min max step defaultValue:value dirName align useMap');
    reflect('Input', 'flag', 'defaultChecked:checked');
    reflect('Input TextArea', 'limit', 'maxLength minLength');
    reflect('Input', 'count', 'size', 20, 1);
    reflect('TextArea', 'count', 'cols', 20, 1);
    reflect('TextArea', 'count', 'rows', 2, 1);
    reflect('TextArea', 'text', 'dirName');
    reflect('Select', 'count', 'size', 0);
    reflect('Label', 'text', 'htmlFor:for');
    reflect('IFrame', 'text', 'srcdoc width height align scrolling frameBorder marginHeight marginWidth');
    reflect('IFrame Image', 'link', 'longDesc');
    reflect('IFrame', 'flag', 'credentialless');
    reflect('Image Object', 'text', 'align border useMap');
    reflect('Image Object', 'count', 'hspace vspace', 0);
    reflect('Image', 'flag', 'isMap');
    reflect('Object', 'link', 'data');
    reflect('Object Embed', 'text', 'width height');
    reflect('Video Source', 'count', 'width height', 0);
    reflect('OList', 'flag', 'reversed');
    reflect('OList', 'int', 'start', 1);
    reflect('LI', 'int', 'value', 0);
    reflect('OptGroup', 'text', 'label');
    reflect('Details', 'text', 'name');
    reflect('Div Paragraph Heading HR Table TableCell TableRow TableSection TableCol TableCaption Legend', 'text', 'align');
    reflect('HR', 'text', 'color size width');
    reflect('HR', 'flag', 'noShade');
    reflect('BR', 'text', 'clear');
    reflect('Body', 'text', 'text link vLink aLink bgColor');
    reflect('Body', 'link', 'background');
    reflect('Table TableCell TableRow', 'text', 'bgColor');
    reflect('Table TableCell TableCol', 'text', 'width');
    reflect('Table', 'text', 'border frame rules summary cellPadding cellSpacing');
    reflect('TableCell', 'text', 'height axis');
    reflect('TableCell', 'flag', 'noWrap');
    reflect('TableCell TableRow TableSection TableCol', 'text', 'vAlign ch:char chOff:charoff');
    reflect('TableCell', 'count', 'colSpan', 1, 1);
    reflect('TableCell', 'count', 'rowSpan', 1);
    reflect('TableCol', 'count', 'span', 1, 1);
    reflect('UList OList DList Menu', 'flag', 'compact');
    reflect('UList LI', 'text', 'type');
    reflect('Script', 'text', 'htmlFor:for event');
    reflect('Link', 'text', 'imageSrcset imageSizes charset rev target');
    reflect('Anchor Area', 'text', 'coords shape');
    reflect('Anchor', 'text', 'charset rev');

    // Every HTML element's.
    const H = HTMLElement.prototype;
    const here = (name, get, set) => { if (!(name in H)) define(H, name, get, set); };
    here('inert', ...kinds.flag('inert'));
    here('autocapitalize', ...kinds.text('autocapitalize'));
    here('draggable', function () {
      const v = (this.getAttribute('draggable') ?? '').toLowerCase();
      return v === 'true' || (v !== 'false' && (this.localName === 'img' || (this.localName === 'a' && this.hasAttribute('href'))));
    }, function (v) { this.setAttribute('draggable', String(!!v)); });
    // (Said by the nearest element around it that says.)
    const inherited = (el, attr, means, otherwise) => {
      for (let e = el; e; e = e.parentElement) {
        const v = means[(e.getAttribute(attr) ?? '-').toLowerCase()];
        if (v !== undefined) return v;
      }
      return otherwise;
    };
    here('spellcheck', function () { return inherited(this, 'spellcheck', { 'true': true, '': true, 'false': false }, true); },
         function (v) { this.setAttribute('spellcheck', String(!!v)); });
    here('translate', function () { return inherited(this, 'translate', { yes: true, '': true, no: false }, true); },
         function (v) { this.setAttribute('translate', v ? 'yes' : 'no'); });
    here('contentEditable', function () {
      const v = (this.getAttribute('contenteditable') ?? 'inherit').toLowerCase();
      return v === '' ? 'true' : ['true', 'false', 'plaintext-only'].includes(v) ? v : 'inherit';
    }, function (v) {
      v = String(v).toLowerCase();
      if (!['true', 'false', 'plaintext-only', 'inherit'].includes(v)) throw new DOMException("The value provided ('" + v + "') is not one of 'true', 'false', 'plaintext-only', or 'inherit'.", 'SyntaxError');
      if (v === 'inherit') this.removeAttribute('contenteditable'); else this.setAttribute('contenteditable', v);
    });
    here('outerText', function () { return this.innerText; }, function (v) { this.replaceWith(document.createTextNode(String(v))); });

    // ARIA attributes: null when there's none.
    const E = Element.prototype;
    for (const name of ('Atomic AutoComplete Busy BrailleLabel BrailleRoleDescription Checked ColCount ColIndex ColIndexText ColSpan Current Description ' +
                        'Disabled Expanded HasPopup Hidden Invalid KeyShortcuts Label Level Live Modal MultiLine MultiSelectable Orientation Placeholder ' +
                        'PosInSet Pressed ReadOnly Relevant Required RoleDescription RowCount RowIndex RowIndexText RowSpan Selected SetSize Sort ValueMax ' +
                        'ValueMin ValueNow ValueText').split(' ')) {
      const attr = 'aria-' + name.toLowerCase();
      if (!(('aria' + name) in E))
        define(E, 'aria' + name, function () { return this.getAttribute(attr); },
               function (v) { if (v === null || v === undefined) this.removeAttribute(attr); else this.setAttribute(attr, String(v)); });
    }
    for (const [name, side] of [['clientTop', 'borderTopWidth'], ['clientLeft', 'borderLeftWidth']])
      if (!(name in E)) define(E, name, function () { return Math.round(parseFloat(getComputedStyle(this)[side])) || 0; });

    // Labels and what they're for.
    const labelable = (el) => /^(button|input|meter|output|progress|select|textarea)$/.test(el.localName) && el.type !== 'hidden';
    const controlOf = (label) => {
      if (!label.hasAttribute('for')) return Array.prototype.find.call(label.querySelectorAll('button,input,meter,output,progress,select,textarea'), labelable) || null;
      const id = label.getAttribute('for'), root = label.getRootNode();
      const el = id && root.getElementById ? root.getElementById(id) : null;
      return el && labelable(el) ? el : null;
    };
    define(HTMLLabelElement.prototype, 'control', function () { return controlOf(this); });
    for (const name of ['Button', 'Input', 'Meter', 'Output', 'Progress', 'Select', 'TextArea'])
      define(protoOf('HTML' + name + 'Element'), 'labels', function () {
        if (!labelable(this)) return null;
        const el = this;
        return liveList(el, 'labels', () => Array.prototype.filter.call(el.getRootNode().querySelectorAll('label'), l => controlOf(l) === el));
      });

    // Tables.
    const kids = (el, ...names) => Array.prototype.filter.call(el.children, c => names.includes(c.localName) && c.namespaceURI === el.namespaceURI);
    const make = (el, name) => el.ownerDocument.createElement(name);
    const rowsOf = (t) => {
      const sections = (name) => kids(t, name).flatMap(s => kids(s, 'tr'));
      return [...sections('thead'), ...Array.prototype.flatMap.call(t.children, c => (c.localName === 'tr' ? [c] : c.localName === 'tbody' ? kids(c, 'tr') : [])), ...sections('tfoot')];
    };
    const outside = (i, n) => new DOMException('The index provided (' + i + ') is outside the range [-1, ' + n + '].', 'IndexSizeError');
    const insertAt = (el, list, name, i) => {
      i = i === undefined ? -1 : i | 0;
      if (i < -1 || i > list.length) throw outside(i, list.length);
      const made = make(el, name);
      el.insertBefore(made, i === -1 || i === list.length ? null : list[i]);
      return made;
    };
    const removeAt = (list, i) => {
      i = i | 0;
      if (i < -1 || i >= list.length) throw outside(i, list.length);
      const gone = list[i === -1 ? list.length - 1 : i];
      if (gone) gone.remove();
    };
    const T = HTMLTableElement.prototype;
    const listOn = (proto, name, compute) => define(proto, name, function () { const el = this; return liveList(el, name, () => compute(el)); });
    listOn(T, 'rows', rowsOf);
    listOn(T, 'tBodies', t => kids(t, 'tbody'));
    const first = (t, name) => kids(t, name)[0] || null;
    const placed = { caption: (t) => t.firstChild, thead: (t) => Array.prototype.find.call(t.children, c => c.localName !== 'caption' && c.localName !== 'colgroup') || null, tfoot: () => null };
    for (const [prop, name] of [['caption', 'caption'], ['tHead', 'thead'], ['tFoot', 'tfoot']]) {
      const set = (t, v) => {
        if (v !== null && (!(v instanceof Element) || v.localName !== name)) throw new (v instanceof Element ? DOMException : TypeError)('Not a <' + name + '>.', 'HierarchyRequestError');
        first(t, name)?.remove();
        if (v) t.insertBefore(v, placed[name](t));
      };
      define(T, prop, function () { return first(this, name); }, function (v) { set(this, v ?? null); });
      const called = prop[0].toUpperCase() + prop.slice(1);
      methodsOn(T, {
        ['create' + called]() { const had = first(this, name); if (had) return had; const made = make(this, name); set(this, made); return made; },
        ['delete' + called]() { first(this, name)?.remove(); },
      });
    }
    methodsOn(T, {
      createTBody() {
        const made = make(this, 'tbody'), last = kids(this, 'tbody').pop();
        this.insertBefore(made, last ? last.nextSibling : null);
        return made;
      },
      insertRow(index) {
        const i = index === undefined ? -1 : index | 0, rows = rowsOf(this);
        if (i < -1 || i > rows.length) throw outside(i, rows.length);
        const row = make(this, 'tr');
        if (!rows.length) (kids(this, 'tbody').pop() || this.createTBody()).appendChild(row);
        else if (i === -1 || i === rows.length) rows[rows.length - 1].parentNode.appendChild(row);
        else rows[i].parentNode.insertBefore(row, rows[i]);
        return row;
      },
      deleteRow(index) { removeAt(rowsOf(this), index); },
    });
    const section = HTMLTableSectionElement.prototype, row = HTMLTableRowElement.prototype;
    listOn(section, 'rows', s => kids(s, 'tr'));
    methodsOn(section, { insertRow(i) { return insertAt(this, kids(this, 'tr'), 'tr', i); }, deleteRow(i) { removeAt(kids(this, 'tr'), i); } });
    listOn(row, 'cells', r => kids(r, 'td', 'th'));
    methodsOn(row, { insertCell(i) { return insertAt(this, kids(this, 'td', 'th'), 'td', i); }, deleteCell(i) { removeAt(kids(this, 'td', 'th'), i); } });
    define(row, 'rowIndex', function () { const t = this.closest('table'); return t ? rowsOf(t).indexOf(this) : -1; });
    define(row, 'sectionRowIndex', function () { const p = this.parentElement; return p ? kids(p, 'tr').indexOf(this) : -1; });
    define(HTMLTableCellElement.prototype, 'cellIndex', function () { const p = this.parentElement; return p && p.localName === 'tr' ? kids(p, 'td', 'th').indexOf(this) : -1; });

    // Numbers in meters and progress bars.
    const number = (el, name, otherwise) => { const s = el.getAttribute(name), n = s === null || s.trim() === '' ? NaN : Number(s); return Number.isFinite(n) ? n : otherwise; };
    const numberSet = (name) => function (v) { v = Number(v); if (!Number.isFinite(v)) throw new TypeError('The provided double value is non-finite.'); this.setAttribute(name, String(v)); };
    const M = HTMLMeterElement.prototype, between = (v, lo, hi) => Math.min(Math.max(v, lo), hi);
    define(M, 'min', function () { return number(this, 'min', 0); }, numberSet('min'));
    define(M, 'max', function () { return Math.max(number(this, 'max', 1), this.min); }, numberSet('max'));
    define(M, 'value', function () { return between(number(this, 'value', 0), this.min, this.max); }, numberSet('value'));
    define(M, 'low', function () { return between(number(this, 'low', this.min), this.min, this.max); }, numberSet('low'));
    define(M, 'high', function () { return between(number(this, 'high', this.max), this.low, this.max); }, numberSet('high'));
    define(M, 'optimum', function () { return between(number(this, 'optimum', (this.min + this.max) / 2), this.min, this.max); }, numberSet('optimum'));
    const P = HTMLProgressElement.prototype;
    define(P, 'max', function () { const n = number(this, 'max', 1); return n > 0 ? n : 1; }, numberSet('max'));
    define(P, 'value', function () { return between(number(this, 'value', 0), 0, this.max); }, numberSet('value'));
    define(P, 'position', function () { return this.hasAttribute('value') ? this.value / this.max : -1; });

    // Fields: what's selected in them, and their values as numbers and dates. (The browser has
    // the selection; kept here is the direction a script gave it, and all of it without one.)
    const I = HTMLInputElement.prototype, A = HTMLTextAreaElement.prototype;
    const ranges = new WeakMap();
    const selectable = (el) => el.localName === 'textarea' || /^(text|search|url|tel|password)$/.test(el.type);
    const rangeOf = (el) => {
      const n = el.value.length, now = caretOf ? caretOf(el) : null, r = ranges.get(el);
      if (now) {
        const start = Math.min(now[0], now[1]), end = Math.max(now[0], now[1]);
        if (r && r.start === start && r.end === end && (start === end || (r.direction === 'backward') === (now[1] < now[0]))) return r;
        return { start, end, direction: now[1] < now[0] ? 'backward' : now[1] > now[0] ? 'forward' : 'none' };
      }
      if (r && r.end <= n) return r;
      const at = el.value === el.defaultValue ? 0 : n;
      return { start: at, end: at, direction: 'none' };
    };
    const setRange = (el, start, end, direction) => {
      const n = el.value.length;
      end = Math.min(end >>> 0, n);
      start = Math.min(start >>> 0, end);
      picked = start < end ? el : picked === el ? null : picked;
      ranges.set(el, { start, end, direction: direction === 'forward' || direction === 'backward' ? direction : 'none' });
      if (caretOf) direction === 'backward' ? caretOf(el, end, start) : caretOf(el, start, end);
    };
    const refuse = (what) => { throw new DOMException("The input element's type does not support " + what + '.', 'InvalidStateError'); };
    for (const proto of [I, A]) {
      define(proto, 'selectionStart', function () { return selectable(this) ? rangeOf(this).start : null; },
             function (v) { if (!selectable(this)) refuse('selection'); const r = rangeOf(this); setRange(this, v, Math.max(v >>> 0, r.end), r.direction); });
      define(proto, 'selectionEnd', function () { return selectable(this) ? rangeOf(this).end : null; },
             function (v) { if (!selectable(this)) refuse('selection'); const r = rangeOf(this); setRange(this, r.start, v, r.direction); });
      define(proto, 'selectionDirection', function () { return selectable(this) ? rangeOf(this).direction : null; },
             function (v) { if (!selectable(this)) refuse('selection'); const r = rangeOf(this); setRange(this, r.start, r.end, v); });
      methodsOn(proto, {
        select() { if (selectable(this)) { setRange(this, 0, this.value.length, 'none'); if (!caretOf?.(this)) this.dispatchEvent(new Event('select', { bubbles: true })); } },
        setSelectionRange(start, end, direction) { if (!selectable(this)) refuse('selection'); setRange(this, start, end, direction); },
        setRangeText(text, start, end, mode = 'preserve') {
          if (!selectable(this)) refuse('selection');
          text = String(text);
          const r = rangeOf(this), v = this.value;
          if (start === undefined) { start = r.start; end = r.end; }
          if (start > end) throw new DOMException('The start is after the end.', 'IndexSizeError');
          start = Math.min(start, v.length); end = Math.min(end, v.length);
          this.value = v.slice(0, start) + text + v.slice(end);
          const after = start + text.length, shift = (at) => (at > end ? at + text.length - (end - start) : at > start ? (at === r.end ? after : start) : at);
          if (mode === 'select') setRange(this, start, after);
          else if (mode === 'start') setRange(this, start, start);
          else if (mode === 'end') setRange(this, after, after);
          else setRange(this, shift(r.start), shift(r.end), r.direction);
        },
      });
    }
    define(A, 'defaultValue', function () { return this.textContent; }, function (v) { this.textContent = String(v); });
    define(A, 'textLength', function () { return this.value.length; });
    define(HTMLOutputElement.prototype, 'defaultValue', function () { return this.textContent; }, function (v) { this.textContent = String(v); });
    if (global.HTMLMapElement) define(HTMLMapElement.prototype, 'areas', function () { return this.getElementsByTagName('area'); });
    const fileLists = new WeakMap();                                     // each one's list, and which choosing it's of
    define(I, 'files', function () {
      if (this.type !== 'file' || typeof FileList !== 'function') return null;
      const had = fileLists.get(this), now = filesOf(this, had ? had.at : -1);
      if (!now) return had ? had.list : new FileList();
      const list = new FileList(now.slice(1).map(([name, type, lastModified, b]) => new File([b], name, { type, lastModified })));
      fileLists.set(this, { at: now[0], list });
      return list;
    }, function (v) {                                                    // (a page's own drop zone gives it those dropped)
      if (this.type !== 'file' || !(v instanceof FileList)) return;
      const at = filesOf(this, 0, Array.from(v, (f) => [f.name, f.type, f.lastModified, f[bytes].slice().buffer]));
      fileLists.set(this, { at, list: v });
    });
    const DAY = 86400000;
    const toNumber = { number: Number, range: Number, date: (v) => Date.parse(v + 'T00:00Z'), 'datetime-local': (v) => Date.parse(v + 'Z'),
                       time: (v) => Date.parse('1970-01-01T' + v + 'Z'), week: (v) => {
                         const m = /^(\d{4,})-W(\d\d)$/.exec(v);
                         if (!m) return NaN;
                         const jan4 = Date.UTC(+m[1], 0, 4);
                         return jan4 - ((new Date(jan4).getUTCDay() + 6) % 7) * DAY + (m[2] - 1) * 7 * DAY;
                       }, month: (v) => { const m = /^(\d{4,})-(\d\d)$/.exec(v); return m ? (m[1] - 1970) * 12 + (m[2] - 1) : NaN; } };
    const clock = (d) => d.toISOString().slice(11, 23).replace(/:00\.000$|\.000$/, '');
    const fromNumber = { number: String, range: String, date: (n) => new Date(n).toISOString().slice(0, 10), time: (n) => clock(new Date(((n % DAY) + DAY) % DAY)),
                         'datetime-local': (n) => new Date(n).toISOString().slice(0, 11) + clock(new Date(n)),
                         month: (n) => String(1970 + Math.floor(n / 12)).padStart(4, '0') + '-' + String(((n % 12) + 12) % 12 + 1).padStart(2, '0'),
                         week: (n) => {
                           const thursday = new Date(n + (3 - (new Date(n).getUTCDay() + 6) % 7) * DAY), y = thursday.getUTCFullYear();
                           return String(y).padStart(4, '0') + '-W' + String(1 + Math.floor((thursday - Date.UTC(y, 0, 1)) / (7 * DAY))).padStart(2, '0');
                         } };
    const numeric = (el) => (el.value.trim() === '' || !toNumber[el.type] ? NaN : toNumber[el.type](el.value));
    define(I, 'valueAsNumber', function () { return numeric(this); }, function (v) {
      if (!fromNumber[this.type]) refuse('valueAsNumber');
      v = Number(v);
      if (v === Infinity || v === -Infinity) throw new TypeError('The value provided is infinite.');
      this.value = Number.isNaN(v) ? '' : fromNumber[this.type](v);
    });
    const dated = (el) => ['date', 'month', 'week', 'time'].includes(el.type);
    define(I, 'valueAsDate', function () {
      const n = dated(this) ? numeric(this) : NaN;
      return Number.isNaN(n) ? null : this.type === 'month' ? new Date(Date.UTC(1970, n)) : new Date(n);
    }, function (v) {
      if (!dated(this)) refuse('valueAsDate');
      if (v === null || Number.isNaN(v.getTime())) this.value = '';
      else this.value = fromNumber[this.type](this.type === 'month' ? (v.getUTCFullYear() - 1970) * 12 + v.getUTCMonth() : v.getTime());
    });
    const steps = { number: 1, range: 1, date: DAY, 'datetime-local': 1000, time: 1000, week: 7 * DAY, month: 1 };
    const usual = { 'datetime-local': 60, time: 60 };
    const step = (el, by) => {
      if (!steps[el.type]) refuse('stepping');
      if ((el.getAttribute('step') ?? '').toLowerCase() === 'any') refuse('stepping when its step is "any"');
      const given = Number(el.getAttribute('step')), unit = (given > 0 ? given : usual[el.type] || 1) * steps[el.type];
      const limit = (name) => (el.getAttribute(name) ? toNumber[el.type](el.getAttribute(name)) : NaN);
      const lo = limit('min'), hi = limit('max'), base = Number.isNaN(lo) ? 0 : lo;
      const from = numeric(el), at = Number.isNaN(from) ? 0 : from, off = (at - base) / unit, whole = Math.abs(off - Math.round(off)) < 1e-9;
      let k = whole ? Math.round(off) + by : by > 0 ? Math.ceil(off) + by - 1 : Math.floor(off) + by + 1;
      if (!Number.isNaN(hi)) k = Math.min(k, Math.floor((hi - base) / unit + 1e-9));
      if (!Number.isNaN(lo)) k = Math.max(k, 0);
      if (by > 0 ? base + k * unit < at : base + k * unit > at) return;
      el.value = fromNumber[el.type](Number((base + k * unit).toPrecision(15)));
    };
    methodsOn(I, { stepUp(n = 1) { if (n | 0) step(this, n | 0); }, stepDown(n = 1) { if (n | 0) step(this, -(n | 0)); } });
    define(HTMLFormElement.prototype, 'length', function () { return this.elements.length; });

    // What's on the page by its name, as old pages say it: form.email, form.elements.email,
    // document.forms.login, document.login. Several radio buttons of one name are a list with
    // the ticked one's value.
    const listed = Object.getPrototypeOf(document.createElement('div').childNodes);
    const isCalled = (e, k) => e.id === k || e.getAttribute('name') === k;
    function RadioNodeList() { throw new TypeError('Illegal constructor'); }
    RadioNodeList.prototype = Object.create(listed, { constructor: { value: RadioNodeList, writable: true, configurable: true }, [Symbol.toStringTag]: { value: 'RadioNodeList', configurable: true } });
    const radios = (l) => Array.prototype.filter.call(l, (e) => e.localName === 'input' && e.type === 'radio');
    define(RadioNodeList.prototype, 'value', function () { const on = radios(this).find((e) => e.checked); return on ? on.value : ''; },
           function (v) { const e = radios(this).find((x) => x.value === String(v)); if (e) e.checked = true; });
    const several = (items, k) => {
      const those = items.filter((e) => isCalled(e, k));
      return those.length > 1 ? Object.setPrototypeOf(Array.from(those), RadioNodeList.prototype) : those[0];
    };
    const collection = (name, named) => {
      function C() { throw new TypeError('Illegal constructor'); }
      Object.defineProperty(C, 'name', { value: name });
      C.prototype = Object.create(listed, { constructor: { value: C, writable: true, configurable: true }, [Symbol.toStringTag]: { value: name, configurable: true },
        namedItem: { value(k) { return named(Array.from(this), String(k)) ?? null; }, writable: true, configurable: true } });
      return { C, more: { methods: C.prototype, named } };
    };
    const fields = collection('HTMLFormControlsCollection', several), those = collection('HTMLCollection', (items, k) => items.find((e) => isCalled(e, k)));
    global.HTMLFormControlsCollection = fields.C;
    global.RadioNodeList = RadioNodeList;
    const getterOf = (o, name) => { for (; o; o = Object.getPrototypeOf(o)) { const d = Object.getOwnPropertyDescriptor(o, name); if (d) return d.get; } return null; };
    const elementsOf = getterOf(HTMLFormElement.prototype, 'elements');
    for (const C of [HTMLFormElement, HTMLFieldSetElement])
      define(C.prototype, 'elements', function () { return liveNamed(this, 'elements', () => elementsOf.call(this), fields.more); });
    for (const name of ['forms', 'images', 'links', 'embeds', 'anchors', 'scripts']) {
      const all = getterOf(Document.prototype, name);
      if (all) define(Document.prototype, name, function () { return liveNamed(this, name, () => Array.from(all.call(this)), those.more); });
    }
    HTMLFormElement.prototype[Symbol.iterator] = function () { return Array.from(this.elements)[Symbol.iterator](); };
    Object.defineProperty(HTMLFormElement.prototype, Symbol.iterator, { enumerable: false });
    // Under a type's own properties: asked only for what nothing else has.
    const under = (proto, find) => {
      const base = Object.getPrototypeOf(proto);
      Object.setPrototypeOf(proto, new Proxy(Object.create(base), {
        get(t, k, r) {
          if (typeof k !== 'string' || Reflect.has(t, k)) return Reflect.get(t, k, r);
          return r === proto || r === null || typeof r !== 'object' ? undefined : find(r, k);
        },
      }));
    };
    const digits = /^\d+$/;
    under(HTMLFormElement.prototype, (form, k) => {
      if (digits.test(k)) return form.elements[k];
      return everNamed(k) && Object.prototype.isPrototypeOf.call(HTMLFormElement.prototype, form) ? several(elementsOf.call(form), k) : undefined;
    });
    under(HTMLSelectElement.prototype, (select, k) => (digits.test(k) ? select.options[k] : undefined));
    // (What's asked of a document most, not by way of that.)
    for (const name of ['nodeType', 'ownerDocument', 'parentNode', 'childNodes', 'firstChild', 'lastChild', 'nodeName']) {
      const d = Object.getOwnPropertyDescriptor(Node.prototype, name);
      if (d && !Object.hasOwn(Document.prototype, name)) Object.defineProperty(Document.prototype, name, d);
    }
    under(Document.prototype, (doc, k) => {
      if (!everNamed(k) || !/^[A-Za-z_][\w-]*$/.test(k) || doc.nodeType !== 9) return undefined;
      const l = doc.querySelectorAll('form[name="N"],iframe[name="N"],img[name="N"],embed[name="N"],object[name="N"],object[id="N"]'.replaceAll('N', k));
      return l.length > 1 ? l : l[0]?.localName === 'iframe' ? l[0].contentWindow : l[0];
    });

    Object.defineProperty(HTMLOutputElement.prototype, 'value', { get() { return this.textContent; }, set(v) { this.textContent = String(v); }, configurable: true, enumerable: true });
    Object.assign(inputNumbers, { of: toNumber, unit: steps, usual });
    for (const [name, side, by] of [['x', 'left', 'scrollX'], ['y', 'top', 'scrollY']])
      define(HTMLImageElement.prototype, name, function () { return Math.round(this.getBoundingClientRect()[side] + (global[by] || 0)); });

    // What's kept on Element for every element, on the types pages look for it on too.
    const down = (names, keys) => {
      for (const name of names) {
        const proto = protoOf(name);
        for (const key of proto ? keys : []) {
          const d = Object.getOwnPropertyDescriptor(E, key);
          if (d && !Object.getOwnPropertyDescriptor(proto, key)) Object.defineProperty(proto, key, d);
        }
      }
    };
    down(['HTMLAnchorElement', 'HTMLAreaElement', 'HTMLBaseElement', 'HTMLLinkElement'], ['href']);
    down(['HTMLImageElement', 'HTMLScriptElement', 'HTMLIFrameElement', 'HTMLEmbedElement', 'HTMLSourceElement', 'HTMLTrackElement', 'HTMLInputElement', 'HTMLMediaElement'], ['src']);
    down(['HTMLElement', 'SVGElement'], ['dataset']);

    // Lists, whose own length this is.
    define(HTMLCollection.prototype, 'length', function () {
      const own = this && Object.getOwnPropertyDescriptor(this, 'length');
      if (!own || typeof own.value !== 'number') throw new TypeError('Illegal invocation');
      return own.value;
    });

    // Namespaces, looked up as the DOM standard does.
    const namespaceFor = (n, prefix) => {
      for (n = n.nodeType === 9 ? n.documentElement : n.nodeType === 2 ? n.ownerElement : n.nodeType === 1 ? n : n.parentElement; n; n = n.parentElement) {
        if (n.namespaceURI !== null && (n.prefix || null) === prefix) return n.namespaceURI;
        const v = n.getAttribute(prefix === null ? 'xmlns' : 'xmlns:' + prefix);
        if (v !== null) return v || null;
      }
      return prefix === 'xml' ? 'http://www.w3.org/XML/1998/namespace' : prefix === 'xmlns' ? 'http://www.w3.org/2000/xmlns/' : null;
    };
    methodsOn(Node.prototype, {
      lookupNamespaceURI(prefix) { return namespaceFor(this, prefix === undefined || prefix === null || prefix === '' ? null : String(prefix)); },
      isDefaultNamespace(ns) { return namespaceFor(this, null) === (ns || null); },
      lookupPrefix(ns) {
        for (let n = this.nodeType === 9 ? this.documentElement : this.nodeType === 1 ? this : this.parentElement; ns && n; n = n.parentElement) {
          if (n.namespaceURI === ns && n.prefix) return n.prefix;
          for (const a of n.getAttributeNames()) if (a.startsWith('xmlns:') && n.getAttribute(a) === ns) return a.slice(6);
        }
        return null;
      },
    });

    // The document's.
    const D = Document.prototype;
    const on = (name, get, set) => { if (!(name in D)) define(D, name, get, set); };
    on('doctype', function () { return Array.prototype.find.call(this.childNodes, n => n.nodeType === 10) || null; });
    for (const k of ['xmlVersion', 'xmlEncoding']) on(k, function () { return null; });
    on('xmlStandalone', function () { return false; });
    on('inputEncoding', function () { return this.characterSet; });
    const loadedAt = new Date(), two = (n) => String(n).padStart(2, '0');
    on('lastModified', function () {
      const d = loadedAt;
      return two(d.getMonth() + 1) + '/' + two(d.getDate()) + '/' + d.getFullYear() + ' ' + two(d.getHours()) + ':' + two(d.getMinutes()) + ':' + two(d.getSeconds());
    });
    on('dir', function () { return this.documentElement ? this.documentElement.dir : ''; }, function (v) { if (this.documentElement) this.documentElement.dir = v; });
    // (All of the page can be written in: its body, as if it said so.)
    const designed = new WeakSet();
    on('designMode', function () { return designed.has(this) ? 'on' : 'off'; }, function (v) {
      const is = String(v).toLowerCase();
      if (is === 'on') { designed.add(this); if (this.body) this.body.contentEditable = 'true'; }
      else if (is === 'off' && designed.delete(this) && this.body) this.body.contentEditable = 'inherit';
    });
    for (const [name, what] of [['embeds', 'embed'], ['plugins', 'embed'], ['anchors', 'a[name]'], ['applets', '']])
      on(name, function () { const d = this; return liveList(d, name, () => (what ? Array.from(d.querySelectorAll(what)) : [])); });
    // Full screen: an element by itself on the whole of it. The window's asked for that
    // first (only just after a click: the host says), and the element shown so once it is.
    // One in a frame: its <iframe> is, in the page it's in.
    if (global.__xwebFull) {
      const full = global.__xwebFull, stack = [];
      let asked = [], leaving = [];
      delete global.__xwebFull;
      const internal = (name, value) => Object.defineProperty(global, name, { value, configurable: true, enumerable: false });
      const top = () => stack[stack.length - 1] || null;
      const tell = (el, type) => full('tell', el.isConnected ? el : document.documentElement, type);
      const refuse = (el, no, why) => queueMicrotask(() => { tell(el, 'fullscreenerror'); no(new TypeError(why)); });
      const put = (el) => {
        const at = stack.indexOf(el);
        if (at >= 0) stack.splice(at, 1);
        stack.push(el);
        full('show', el);
        tell(el, 'fullscreenchange');
      };
      const request = (el) => new Promise((ok, no) => {
        if (!el.isConnected || el.localName === 'dialog') return refuse(el, no, "Failed to execute 'requestFullscreen' on 'Element': it can't be shown on the full screen");
        if (el === top()) return ok();
        const one = { el, ok, no };
        asked.push(one);
        if (!full('ask')) { asked = asked.filter((a) => a !== one); return refuse(el, no, "Failed to execute 'requestFullscreen' on 'Element': API can only be initiated by a user gesture."); }
        setTimeout(() => { if (asked.includes(one)) { asked = asked.filter((a) => a !== one); refuse(el, no, 'Fullscreen request denied'); } }, 5000);
      });
      const leave = () => new Promise((ok, no) => {
        if (!stack.length) return no(new TypeError("Failed to execute 'exitFullscreen' on 'Document': Document not active"));
        if (stack.length > 1) {
          const was = stack.pop();
          full('show', top());
          tell(was, 'fullscreenchange');
          return ok();
        }
        leaving.push(ok);
        full('leave');
      });
      const off = () => {
        const was = top(), told = leaving, refused = asked;
        stack.length = 0;
        leaving = [];
        asked = [];
        for (const a of refused) refuse(a.el, a.no, 'Fullscreen request denied');
        if (was) { full('show', null); tell(was, 'fullscreenchange'); }
        for (const ok of told) ok();
      };
      internal('__xwebFullChanged', (on) => {
        if (!on) return off();
        const now = asked;
        asked = [];
        for (const a of now) {
          if (!a.el.isConnected) { refuse(a.el, a.no, 'Fullscreen request denied'); continue; }
          put(a.el);
          a.ok();
        }
        if (now.length && !stack.length) full('leave');   // (none asked: it's another frame's)
      });
      internal('__xwebFullFrame', (el) => { if (el !== top()) asked.push({ el, ok() {}, no() {} }); });
      internal('__xwebFullGone', () => {
        const was = top();
        while (stack.length && !stack[stack.length - 1].isConnected) stack.pop();
        full('show', top());
        if (was !== top()) tell(document.documentElement, 'fullscreenchange');
        if (!stack.length) full('leave');
      });
      // What a document, or a shadow root, may know of it: the element, or the host it's in.
      const seenFrom = (scope) => {
        for (let el = top(); el; ) {
          const root = el.getRootNode();
          if (root === scope) return el;
          el = root instanceof ShadowRoot ? root.host : null;
        }
        return null;
      };
      methodsOn(Element.prototype, {
        requestFullscreen(options) { return request(this); }, webkitRequestFullscreen() { request(this).catch(() => {}); }, webkitRequestFullScreen() { request(this).catch(() => {}); },
      });
      methodsOn(D, {
        exitFullscreen() { return leave(); }, webkitExitFullscreen() { leave().catch(() => {}); }, webkitCancelFullScreen() { leave().catch(() => {}); },
      });
      for (const k of ['fullscreenElement', 'webkitFullscreenElement', 'webkitCurrentFullScreenElement']) define(D, k, function () { return seenFrom(this); });
      if (typeof ShadowRoot === 'function') define(ShadowRoot.prototype, 'fullscreenElement', function () { return seenFrom(this); });
      for (const k of ['fullscreenEnabled', 'webkitFullscreenEnabled']) define(D, k, () => full('may'));
      for (const k of ['fullscreen', 'webkitIsFullScreen']) define(D, k, () => stack.length > 0);
      for (const C of [Element, Document])
        for (const t of ['fullscreenchange', 'fullscreenerror', 'webkitfullscreenchange', 'webkitfullscreenerror'])
          Object.defineProperty(C.prototype, 'on' + t, { value: null, writable: true, configurable: true, enumerable: true });
      if (typeof HTMLVideoElement === 'function') {
        define(HTMLVideoElement.prototype, 'webkitSupportsFullscreen', () => full('may'));
        define(HTMLVideoElement.prototype, 'webkitDisplayingFullscreen', function () { return this === top(); });
        methodsOn(HTMLVideoElement.prototype, {
          webkitEnterFullscreen() { request(this).catch(() => {}); }, webkitEnterFullScreen() { request(this).catch(() => {}); },
          webkitExitFullscreen() { leave().catch(() => {}); }, webkitExitFullScreen() { leave().catch(() => {}); },
        });
      }

      // The pointer held (looking around in 3D): asked for and given as the full screen is.
      let locked = null, wanting = null;
      const deny = (no, name, why) => queueMicrotask(() => { full('tell', null, 'pointerlockerror'); no(new DOMException(why, name)); });
      const lockTo = (el) => { locked = el; full('lockTo', el); full('tell', null, 'pointerlockchange'); };
      methodsOn(Element.prototype, {
        requestPointerLock(options) {
          return new Promise((ok, no) => {
            if (!this.isConnected) return deny(no, 'WrongDocumentError', 'The root document of this element is not valid for pointer lock.');
            if (locked) { if (locked !== this) lockTo(this); return ok(); }
            if (wanting) return deny(no, 'InUseAttributeError', 'Another request is waiting.');
            wanting = { el: this, ok, no };
            if (full('lock')) return;
            wanting = null;
            deny(no, 'NotAllowedError', 'A user gesture is required to request Pointer Lock.');
          });
        },
      });
      methodsOn(D, { exitPointerLock() { if (locked) full('unlock'); } });
      define(D, 'pointerLockElement', function () {
        for (let el = locked; el; ) {
          const root = el.getRootNode();
          if (root === this) return el;
          el = root instanceof ShadowRoot ? root.host : null;
        }
        return null;
      });
      for (const t of ['pointerlockchange', 'pointerlockerror'])
        Object.defineProperty(D, 'on' + t, { value: null, writable: true, configurable: true, enumerable: true });
      internal('__xwebLockChanged', (on) => {
        const asked = wanting;
        wanting = null;
        if (on && asked && asked.el.isConnected) { lockTo(asked.el); asked.ok(); return; }
        if (on) { if (!locked) full('unlock'); return; }
        if (asked) deny(asked.no, 'NotAllowedError', 'The pointer could not be held.');
        if (locked) lockTo(null);
      });
      internal('__xwebLockGone', () => { lockTo(null); full('unlock'); });
    }
    for (const k of ['fullscreenEnabled', 'fullscreen', 'pictureInPictureEnabled', 'wasDiscarded', 'prerendering']) on(k, function () { return false; });
    for (const k of ['fullscreenElement', 'pointerLockElement', 'pictureInPictureElement']) on(k, function () { return null; });
    // Editing commands: none are done here, and they say so (a copy button can try something else).
    for (const [name, value] of [['execCommand', false], ['queryCommandSupported', false], ['queryCommandEnabled', false], ['queryCommandState', false], ['queryCommandIndeterm', false], ['queryCommandValue', '']])
      if (!(name in D)) methodsOn(D, { [name]() { return value; } });
    if (typeof global.DOMImplementation !== 'function' && document.implementation) {
      const type = illegal('DOMImplementation'), it = document.implementation;
      for (const key of Reflect.ownKeys(it)) {
        const d = Object.getOwnPropertyDescriptor(it, key);
        if (d.configurable) { Object.defineProperty(type.prototype, key, d); delete it[key]; }
      }
      Object.defineProperty(type.prototype, Symbol.toStringTag, { value: 'DOMImplementation', configurable: true });
      Object.setPrototypeOf(it, type.prototype);
      // With its doctype and root element, if it's asked for them.
      const empty = type.prototype.createDocument;
      Object.defineProperty(type.prototype, 'createDocument', { writable: true, configurable: true, enumerable: true,
        value: { createDocument(namespace, qualifiedName, doctype = null) {
          const d = empty.call(this);
          if (doctype) d.appendChild(doctype);
          if (qualifiedName !== null && String(qualifiedName) !== '') d.appendChild(document.createElementNS(namespace, qualifiedName));
          return d;
        } }.createDocument });
      globalType('DOMImplementation', type);
      define(D, 'implementation', function () { return it; });
    }

    // The window's.
    const given = (o, name, get) => { if (!(name in o)) Object.defineProperty(o, name, { get, set(v) { Object.defineProperty(this, name, { value: v, writable: true, configurable: true, enumerable: true }); }, configurable: true, enumerable: true }); };
    for (const k of ['screenX', 'screenY', 'screenLeft', 'screenTop']) given(global, k, () => 0);
    given(global, 'crossOriginIsolated', () => false);
    const bar = { visible: true };
    for (const k of ['locationbar', 'menubar', 'personalbar', 'scrollbars', 'statusbar', 'toolbar']) given(global, k, () => bar);
    if (!('stop' in global)) methodsOn(global, { stop() {} });
    if (!('find' in global)) methodsOn(global, { find() { return false; } });
    if (typeof global.reportError !== 'function')
      methodsOn(global, { reportError(error) {
        const e = new ErrorEvent('error', { message: 'Uncaught ' + String(error), error, cancelable: true });
        if (global.dispatchEvent(e)) console.error(error);
      } });
    for (const [k, of] of [['availWidth', 'width'], ['availHeight', 'height'], ['pixelDepth', 'colorDepth']]) given(screen, k, function () { return screen[of]; });
    for (const k of ['availLeft', 'availTop']) given(screen, k, () => 0);
    given(screen, 'isExtended', () => false);
    if (!('orientation' in screen)) {
      class ScreenOrientation extends EventTarget {
        get type() { return screen.width >= screen.height ? 'landscape-primary' : 'portrait-primary'; }
        get angle() { return 0; }
        lock() { return Promise.reject(new DOMException('screen.orientation.lock() is not available on this device.', 'NotSupportedError')); }
        unlock() {}
      }
      const orientation = new ScreenOrientation();
      orientation.onchange = null;
      globalType('ScreenOrientation', ScreenOrientation);
      given(screen, 'orientation', () => orientation);
    }
    if (!('visualViewport' in global)) {
      class VisualViewport extends EventTarget {
        get width() { return document.documentElement ? document.documentElement.clientWidth : global.innerWidth; }
        get height() { return global.innerHeight; }
        get offsetLeft() { return 0; } get offsetTop() { return 0; } get scale() { return 1; }
        get pageLeft() { return global.scrollX; } get pageTop() { return global.scrollY; }
      }
      const viewport = new VisualViewport();
      viewport.onresize = viewport.onscroll = viewport.onscrollend = null;
      global.addEventListener('resize', () => viewport.dispatchEvent(new Event('resize')));
      globalType('VisualViewport', VisualViewport);
      given(global, 'visualViewport', () => viewport);
    }
    let restoration = 'auto';
    if (!('scrollRestoration' in history)) define(history, 'scrollRestoration', () => restoration, (v) => { if (v === 'auto' || v === 'manual') restoration = v; });
  }
  if (typeof navigator === 'object')
    for (const [k, v] of [['appCodeName', 'Mozilla'], ['product', 'Gecko'], ['productSub', '20030107'], ['vendorSub', ''], ['doNotTrack', null]])
      if (!(k in navigator)) define(navigator, k, { get() { return v; } }.get);
  if (typeof performance === 'object' && !performance.toJSON)
    methodsOn(performance, { toJSON() { return { timeOrigin: this.timeOrigin, timing: this.timing, navigation: this.navigation }; } });

  // What every browser has and pages use without a look first.
  {
    const type = (name, value) => { if (!(name in global)) Object.defineProperty(global, name, { value, writable: true, configurable: true }); };
    const tagged = (name, C) => { Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true }); type(name, C); };
    const D = typeof Document === 'function' && Document.prototype;
    // A range that stays where it was made.
    tagged('StaticRange', class StaticRange {
      #r;
      constructor(o) {
        if (!o || !(o.startContainer instanceof Node) || !(o.endContainer instanceof Node)) throw new TypeError("Failed to construct 'StaticRange': a start and an end are needed.");
        for (const n of [o.startContainer, o.endContainer]) if (n.nodeType === 10 || n.nodeType === 2) throw new DOMException('Neither end can be in a document type or an attribute.', 'InvalidNodeTypeError');
        this.#r = [o.startContainer, o.startOffset >>> 0, o.endContainer, o.endOffset >>> 0];
      }
      get startContainer() { return this.#r[0]; } get startOffset() { return this.#r[1]; }
      get endContainer() { return this.#r[2]; } get endOffset() { return this.#r[3]; }
      get collapsed() { return this.#r[0] === this.#r[2] && this.#r[1] === this.#r[3]; }
    });
    if (typeof DOMPoint === 'function') tagged('DOMQuad', class DOMQuad {
      constructor(...p) { for (let i = 0; i < 4; i++) { const { x = 0, y = 0, z = 0, w = 1 } = p[i] || {}; Object.defineProperty(this, 'p' + (i + 1), { value: new DOMPoint(x, y, z, w), enumerable: true }); } }
      static fromRect({ x = 0, y = 0, width = 0, height = 0 } = {}) { return new DOMQuad({ x, y }, { x: x + width, y }, { x: x + width, y: y + height }, { x, y: y + height }); }
      static fromQuad(q = {}) { return new DOMQuad(q.p1, q.p2, q.p3, q.p4); }
      getBounds() { const p = [this.p1, this.p2, this.p3, this.p4], x = p.map((q) => q.x), y = p.map((q) => q.y), l = Math.min(...x), t = Math.min(...y); return new DOMRect(l, t, Math.max(...x) - l, Math.max(...y) - t); }
      toJSON() { return { p1: this.p1, p2: this.p2, p3: this.p3, p4: this.p4 }; }
    });
    // Atomics, for the memory there is: each script engine's own, so each of these is whole already.
    {
      const at = (a, i, wait) => {
        const kind = Object.prototype.toString.call(a).slice(8, -1);
        if (!ArrayBuffer.isView(a) || (wait ? !/^(Int32|BigInt64)Array$/.test(kind) : !/^(Big)?(Int|Uint)(8|16|32|64)Array$/.test(kind))) throw new TypeError('[object ' + kind + '] is not an integer typed array.');
        const n = Math.trunc(Number(i)) || 0;
        if (n < 0 || n >= a.length) throw new RangeError('Invalid atomic access index');
        return n;
      };
      const change = (f) => (a, i, v) => { const n = at(a, i), was = a[n]; v = typeof was === 'bigint' ? BigInt(v) : Math.trunc(Number(v)) || 0; a[n] = f(was, v); return was; };
      const A = {
        add: change((x, y) => x + y), sub: change((x, y) => x - y), and: change((x, y) => x & y), or: change((x, y) => x | y), xor: change((x, y) => x ^ y), exchange: change((x, y) => y),
        compareExchange(a, i, want, v) { const n = at(a, i), was = a[n], as = new a.constructor(1); as[0] = want; if (was === as[0]) a[n] = v; return was; },
        load(a, i) { return a[at(a, i)]; },
        store(a, i, v) { const n = at(a, i); v = typeof a[n] === 'bigint' ? BigInt(v) : Math.trunc(Number(v)) || 0; a[n] = v; return v; },
        isLockFree(n) { return n === 1 || n === 2 || n === 4 || n === 8; },
        notify(a, i) { at(a, i, true); return 0; },
        wait(a, i) { at(a, i, true); throw new TypeError('Atomics.wait cannot be called in this context'); },
      };
      const atomics = {};
      for (const [k, value] of Object.entries(A)) { Object.defineProperty(value, 'name', { value: k }); Object.defineProperty(atomics, k, { value, writable: true, configurable: true }); }
      Object.defineProperty(atomics, Symbol.toStringTag, { value: 'Atomics', configurable: true });
      type('Atomics', atomics);
    }
    const none = (name, above) => { const C = { [name]: class { constructor() { throw new TypeError('Illegal constructor'); } } }[name]; if (above) { Object.setPrototypeOf(C, above); Object.setPrototypeOf(C.prototype, above.prototype); } tagged(name, C); return C; };
    // (instanceof, for lists that are plain here.)
    const told = (name, is) => { if (name in global) return; Object.defineProperty(none(name), Symbol.hasInstance, { value: is }); };
    told('StyleSheetList', (v) => typeof document === 'object' && !!v && Array.isArray(v) && v.every((s) => s instanceof CSSStyleSheet) && v.length === document.styleSheets.length);
    told('MediaList', (v) => !!v && typeof v === 'object' && 'mediaText' in v);
    told('TimeRanges', (v) => !!v && typeof v === 'object' && typeof v.start === 'function' && typeof v.end === 'function' && 'length' in v);
    if (typeof Element === 'function') told('MathMLElement', (v) => v instanceof Element && v.namespaceURI === 'http://www.w3.org/1998/Math/MathML');
    if (typeof URL === 'function' && D) type('webkitURL', URL);
    if (D) {
      type('clientInformation', navigator);
      for (const k of ['moveTo', 'moveBy', 'resizeTo', 'resizeBy']) type(k, { [k]() {} }[k]);   // (a tab isn't moved)
      const add = (P, o) => { for (const [k, d] of Object.entries(Object.getOwnPropertyDescriptors(o))) if (!(k in P)) Object.defineProperty(P, k, { ...d, enumerable: true, configurable: true }); };
      add(D, {
        async hasStorageAccess() { return true; },
        async requestStorageAccess() {},
        createCDATASection(data) { if (this.contentType === 'text/html') throw new DOMException('This operation is not supported for HTML documents.', 'NotSupportedError'); return this.createTextNode(data); },
        caretPositionFromPoint(x, y) {
          const r = this.caretRangeFromPoint(x, y);
          return r && { offsetNode: r.startContainer, offset: r.startOffset, getClientRect: () => r.getClientRects()[0] || null };
        },
        // (Of the text under the point, the place whose edge is the nearest.)
        caretRangeFromPoint(x, y) {
          const el = this.elementFromPoint(x, y);
          if (!el) return null;
          const r = this.createRange(), w = this.createTreeWalker(el, 4);
          let best = null, far = Infinity, n;
          const off = (b) => Math.hypot(Math.max(b.left - x, 0, x - b.right), 4 * Math.max(b.top - y, 0, y - b.bottom));
          for (let i = 0; i < 2000 && (n = w.nextNode()); i++) { r.selectNodeContents(n); for (const b of r.getClientRects()) { const d = off(b); if (d < far) { far = d; best = n; } } }
          if (!best) { r.setStart(el, 0); r.collapse(true); return r; }
          let lo = 0; far = Infinity;
          for (let i = 0; i < Math.min(best.data.length, 5000); i++) { r.setStart(best, i); r.setEnd(best, i + 1); const b = r.getClientRects()[0]; if (!b) continue; const d = off(b); if (d < far) { far = d; lo = x > (b.left + b.right) / 2 ? i + 1 : i; } if (!d) break; }
          r.setStart(best, lo); r.collapse(true);
          return r;
        },
      });
      if (typeof HTMLDialogElement === 'function') add(HTMLDialogElement.prototype, {
        requestClose(value) { if (this.open && this.dispatchEvent(new Event('cancel', { cancelable: true }))) this.close(value); },
        get closedBy() { const v = (this.getAttribute('closedby') || '').toLowerCase(); return ['any', 'closerequest', 'none'].includes(v) ? v : this.matches(':modal') ? 'closerequest' : 'none'; },
        set closedBy(v) { this.setAttribute('closedby', String(v)); },
      });
      for (const C of [global.HTMLButtonElement, global.HTMLInputElement]) if (typeof C === 'function') add(C.prototype, {
        get popoverTargetElement() { const id = this.getAttribute('popovertarget'); return id ? this.getRootNode().getElementById?.(id) ?? null : null; },
        set popoverTargetElement(v) { if (!v) { this.removeAttribute('popovertarget'); return; } if (!v.id) v.id = 'popover-' + Math.random().toString(36).slice(2); this.setAttribute('popovertarget', v.id); },
        get popoverTargetAction() { const v = (this.getAttribute('popovertargetaction') || '').toLowerCase(); return v === 'show' || v === 'hide' ? v : 'toggle'; },
        set popoverTargetAction(v) { this.setAttribute('popovertargetaction', String(v)); },
      });
      for (const C of [global.HTMLInputElement, global.HTMLSelectElement]) if (typeof C === 'function') add(C.prototype, {
        showPicker() { if (this.disabled || this.readOnly) throw new DOMException('It can\'t be changed.', 'InvalidStateError'); this.focus(); this.click(); },
      });
    }
  }

  // The types of the window's objects, with their members.
  for (const [name, key, above] of [['Navigator', 'navigator'], ['History', 'history'], ['Performance', 'performance', 'EventTarget'],
                                    ['Crypto', 'crypto'], ['Screen', 'screen', 'EventTarget'], ['Location', 'location']]) {
    const it = global[key];
    if (typeof it !== 'object' || !it || typeof global[name] === 'function') continue;
    const type = illegal(name);
    if (above) {
      Object.setPrototypeOf(type, global[above]);
      Object.setPrototypeOf(type.prototype, global[above].prototype);
    }
    Object.defineProperty(type.prototype, 'constructor', { value: type, writable: true, configurable: true, enumerable: false });
    Object.defineProperty(type.prototype, Symbol.toStringTag, { value: name, configurable: true });
    // (A location's members are its own, as the standard has it.)
    for (const k of name === 'Location' ? [] : Reflect.ownKeys(it)) {
      const d = Object.getOwnPropertyDescriptor(it, k);
      if (!d.configurable || typeof k !== 'string' || /^on[a-z]/.test(k)) continue;
      if ('value' in d && typeof d.value !== 'function') define(type.prototype, k, { get() { return d.value; } }.get);
      else Object.defineProperty(type.prototype, k, { ...d, enumerable: true });
      delete it[k];
    }
    Object.setPrototypeOf(it, type.prototype);
    globalType(name, type);
  }
})(this);
)JS";

}  // namespace fbx::xweb
