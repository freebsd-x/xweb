#pragma once

// Web Audio, as pages have it: the contexts, nodes and parameters, in JavaScript over the
// graph that makes the sound (web_audio.h) by one native call, __xwebAudio(what, ...). Read
// in when a page first asks for any of it (Impl::installAudio).
namespace fbx::xweb {

// What there is of it on the window.
inline constexpr const char16_t* kAudioNames[] = {
    u"AnalyserNode", u"AudioBuffer", u"AudioBufferSourceNode", u"AudioContext", u"AudioDestinationNode", u"AudioListener", u"AudioNode",
    u"AudioParam", u"AudioProcessingEvent", u"AudioScheduledSourceNode", u"BaseAudioContext", u"BiquadFilterNode", u"ChannelMergerNode",
    u"ChannelSplitterNode", u"ConstantSourceNode", u"ConvolverNode", u"DelayNode", u"DynamicsCompressorNode", u"GainNode", u"IIRFilterNode",
    u"MediaElementAudioSourceNode", u"OfflineAudioCompletionEvent", u"OfflineAudioContext", u"OscillatorNode", u"PannerNode", u"PeriodicWave",
    u"ScriptProcessorNode", u"StereoPannerNode", u"WaveShaperNode", u"webkitAudioContext", u"webkitOfflineAudioContext",
};

inline constexpr const char* kAudioPrelude = R"JS(
(function (audio, queueTask) {
  'use strict';
  const err = (name, message) => new DOMException(message, name);
  const bad = (name, message) => { throw err(name, message); };
  const own = new WeakMap();
  const $ = (o) => { const s = own.get(o); if (!s) throw new TypeError('Illegal invocation'); return s; };
  const MOST = 3.4028234663852886e38;
  const key = {};   // (for what pages may not make by themselves)
  const number = (v, what) => { v = Number(v); if (!Number.isFinite(v)) throw new TypeError(`${what || 'The value'} is not a finite number.`); return v; };
  const whole = (v) => { v = Number(v); return Number.isFinite(v) ? Math.trunc(v) >>> 0 : 0; };
  const time = (v, what) => { v = number(v, what || 'The time'); if (v < 0) throw new RangeError(`${what || 'The time'} must not be negative.`); return v; };
  const among = (v, list) => { v = String(v); return list.includes(v) ? v : null; };   // (another word: left as it is)
  const chosen = (v, list) => among(v, list) ?? (() => { throw new TypeError(`'${v}' is not one of: ${list.join(', ')}.`); })();
  const handlers = (C, ...names) => {
    for (const name of names) {
      const held = new WeakMap();
      Object.defineProperty(C.prototype, 'on' + name, { configurable: true, enumerable: true,
        get() { const h = held.get(this); return h ? h.fn : null; },
        set(fn) {
          fn = typeof fn === 'function' || (typeof fn === 'object' && fn) ? fn : null;
          let h = held.get(this);
          if (h) { h.fn = fn; return; }
          if (!fn) return;
          h = { fn };
          held.set(this, h);
          this.addEventListener(name, function (e) { if (typeof h.fn === 'function') return h.fn.call(this, e); });
        } });
    }
  };
  const readonly = (C, names) => {
    for (const n of names) Object.defineProperty(C.prototype, n, { configurable: true, enumerable: true, get: { [n]() { return $(this)[n]; } }[n] });
  };

  // ── AudioBuffer ──
  class AudioBuffer {
    constructor(o) {
      if (!o || typeof o !== 'object') throw new TypeError("Failed to construct 'AudioBuffer': options are needed.");
      const channels = o.numberOfChannels === undefined ? 1 : whole(o.numberOfChannels), length = whole(o.length), rate = number(o.sampleRate, 'The sample rate');
      if (channels < 1 || channels > 32 || length < 1) bad('NotSupportedError', `An AudioBuffer of ${channels} channels and ${length} frames can't be made.`);
      if (rate < 3000 || rate > 768000) bad('NotSupportedError', `The sample rate ${rate} is outside the range [3000, 768000].`);
      own.set(this, { sampleRate: Math.fround(rate), length, numberOfChannels: channels, duration: length / rate,
                      data: Array.from({ length: channels }, () => new Float32Array(length)) });
    }
    getChannelData(c) {
      const s = $(this);
      c = whole(c);
      if (c >= s.numberOfChannels) bad('IndexSizeError', `There is no channel ${c}.`);
      return s.data[c];
    }
    copyFromChannel(to, c, start = 0) {
      if (!(to instanceof Float32Array)) throw new TypeError('A Float32Array is needed.');
      const from = this.getChannelData(c);
      start = whole(start);
      if (start < from.length) to.set(from.subarray(start, start + to.length));
    }
    copyToChannel(from, c, start = 0) {
      if (!(from instanceof Float32Array)) throw new TypeError('A Float32Array is needed.');
      const to = this.getChannelData(c);
      start = whole(start);
      if (start < to.length) to.set(from.subarray(0, to.length - start), start);
    }
  }
  readonly(AudioBuffer, ['sampleRate', 'length', 'duration', 'numberOfChannels']);
  const bufferOf = (rate, channels) => {
    const b = Object.create(AudioBuffer.prototype), length = channels[0] ? channels[0].length : 0;
    own.set(b, { sampleRate: rate, length, numberOfChannels: channels.length, duration: length / rate, data: channels });
    return b;
  };

  // ── AudioParam ──
  // [name, value, least, most]
  const P = {
    gain: [['gain', 1]],
    source: [['playbackRate', 1], ['detune', 0]],
    oscillator: [['frequency', 440, -Infinity, Infinity], ['detune', 0]],
    constant: [['offset', 1]],
    pan: [['pan', 0, -1, 1]],
    panner: [['positionX', 0], ['positionY', 0], ['positionZ', 0], ['orientationX', 1], ['orientationY', 0], ['orientationZ', 0]],
    biquad: [['frequency', 350, 0, Infinity], ['detune', 0], ['Q', 1], ['gain', 0]],
    compressor: [['threshold', -24, -100, 0], ['knee', 30, 0, 40], ['ratio', 12, 1, 20], ['attack', Math.fround(0.003), 0, 1], ['release', 0.25, 0, 1]],
    listener: [['positionX', 0], ['positionY', 0], ['positionZ', 0], ['forwardX', 0], ['forwardY', 0], ['forwardZ', -1], ['upX', 0], ['upY', 1], ['upZ', 0]],
  };
  // (Only at the start of a block is it looked at: the standard says so of these.)
  const SLOW = new Set(['source', 'compressor']);
  class AudioParam {
    constructor(k, owner, node, i, [name, value, least = -MOST, most = MOST], ctx) {
      if (k !== key) throw new TypeError('Illegal constructor');
      const nyquist = ctx.sampleRate / 2;
      least = least === -Infinity ? -nyquist : least; most = most === Infinity ? nyquist : most;
      own.set(this, { owner, g: ctx.g, id: node, i, ctx, defaultValue: value, minValue: least, maxValue: most, automationRate: 'a-rate' });
    }
    get value() { const s = $(this); return audio('value', s.g, s.id, s.i); }
    set value(v) { const s = $(this); v = Math.fround(number(v)); audio('set value', s.g, s.id, s.i, v); }
    get automationRate() { return $(this).automationRate; }
    set automationRate(v) { v = among(v, ['a-rate', 'k-rate']); if (v) $(this).automationRate = v; }
    setValueAtTime(v, t) { const s = $(this); v = number(v); audio('change', s.g, s.id, s.i, 0, v, time(t), 0); return this; }
    linearRampToValueAtTime(v, t) { const s = $(this); v = number(v); audio('change', s.g, s.id, s.i, 1, v, time(t), 0); return this; }
    exponentialRampToValueAtTime(v, t) {
      const s = $(this);
      v = Math.fround(number(v));
      if (v === 0) throw new RangeError('The value must not be 0: an exponential ramp never gets there.');
      audio('change', s.g, s.id, s.i, 2, v, time(t), 0);
      return this;
    }
    setTargetAtTime(v, t, constant) { const s = $(this); v = number(v); t = time(t); audio('change', s.g, s.id, s.i, 3, v, t, time(constant, 'The time constant')); return this; }
    setValueCurveAtTime(curve, t, length) {
      const s = $(this);
      curve = Float32Array.from(curve, (v) => number(v));
      if (curve.length < 2) bad('InvalidStateError', 'A curve needs two values at least.');
      t = time(t);
      length = number(length, 'The duration');
      if (length <= 0) throw new RangeError('The duration must be more than 0.');
      audio('change', s.g, s.id, s.i, 4, 0, t, length, curve);
      return this;
    }
    cancelScheduledValues(t) { const s = $(this); audio('cancel', s.g, s.id, s.i, time(t), false); return this; }
    cancelAndHoldAtTime(t) { const s = $(this); audio('cancel', s.g, s.id, s.i, time(t), true); return this; }
  }
  readonly(AudioParam, ['defaultValue', 'minValue', 'maxValue']);

  // ── Nodes ──
  const MODES = ['max', 'clamped-max', 'explicit'], WAYS = ['speakers', 'discrete'];
  class AudioNode extends EventTarget {
    constructor(k) { super(); if (k !== key) throw new TypeError('Illegal constructor'); }
    get context() { return $(this).context; }
    connect(to, output = 0, input = 0) {
      const s = $(this);
      output = whole(output);
      if (output >= s.numberOfOutputs) bad('IndexSizeError', `There is no output ${output}.`);
      if (to instanceof AudioParam) {
        const p = $(to);
        if (p.ctx !== s.ctx) bad('InvalidAccessError', 'That parameter belongs to a different audio context.');
        audio('connect param', s.ctx.g, s.id, output, p.id, p.i);
        return undefined;
      }
      if (!(to instanceof AudioNode)) throw new TypeError("Failed to execute 'connect' on 'AudioNode': an AudioNode or an AudioParam is needed.");
      const d = $(to);
      if (d.ctx !== s.ctx) bad('InvalidAccessError', 'That node belongs to a different audio context.');
      input = whole(input);
      if (input >= d.numberOfInputs) bad('IndexSizeError', `There is no input ${input}.`);
      audio('connect', s.ctx.g, s.id, output, d.id, input);
      return to;
    }
    disconnect(to, output, input) {
      const s = $(this);
      const gone = (o, d, i, p) => audio('disconnect', s.ctx.g, s.id, o, d, i, p);
      if (to === undefined) { gone(-1, -1, -1, -1); return; }
      if (typeof to === 'number') {
        if (whole(to) >= s.numberOfOutputs) bad('IndexSizeError', `There is no output ${to}.`);
        gone(whole(to), -1, -1, -1);
        return;
      }
      const o = output === undefined ? -1 : whole(output);
      if (o >= s.numberOfOutputs) bad('IndexSizeError', `There is no output ${o}.`);
      if (to instanceof AudioParam) { const p = $(to); gone(o, p.id, -1, p.i); return; }
      if (!(to instanceof AudioNode)) throw new TypeError("Failed to execute 'disconnect' on 'AudioNode': an AudioNode or an AudioParam is needed.");
      gone(o, $(to).id, input === undefined ? -1 : whole(input), -1);
    }
    get channelCount() { return $(this).channelCount; }
    set channelCount(v) {
      const s = $(this);
      v = whole(v);
      if (v < 1 || v > (s.most || 32) || (s.fixed && v !== s.channelCount)) bad(s.fixed ? 'InvalidStateError' : 'NotSupportedError', `The channel count can't be ${v} here.`);
      s.channelCount = v;
      audio('set', s.ctx.g, s.id, 'channelCount', v);
    }
    get channelCountMode() { return $(this).channelCountMode; }
    set channelCountMode(v) {
      const s = $(this);
      v = among(v, MODES);
      if (!v) return;
      if ((s.fixed && v !== s.channelCountMode) || (s.most === 2 && v === 'max')) bad(s.fixed ? 'InvalidStateError' : 'NotSupportedError', `The channel count mode can't be '${v}' here.`);
      s.channelCountMode = v;
      audio('set', s.ctx.g, s.id, 'channelCountMode', MODES.indexOf(v));
    }
    get channelInterpretation() { return $(this).channelInterpretation; }
    set channelInterpretation(v) {
      const s = $(this);
      v = among(v, WAYS);
      if (!v) return;
      if (s.kind === 14 && v !== 'discrete') bad('InvalidStateError', "A splitter's channels are discrete.");
      s.channelInterpretation = v;
      audio('set', s.ctx.g, s.id, 'discrete', v === 'discrete' ? 1 : 0);
    }
  }
  readonly(AudioNode, ['numberOfInputs', 'numberOfOutputs']);

  // Those a page has let go of are told to the graph, now and then: it drops what isn't heard.
  const sweep = (ctx) => {
    ctx.kept = ctx.kept.filter(([id, ref]) => ref.deref() !== undefined || (audio('let go', ctx.g, id), false));
    ctx.sweep_at = Math.max(256, ctx.kept.length * 2);
  };
  // `node` made one of `context`'s, of this kind (AudioGraph::Kind).
  const born = (node, context, kind, params, options, extra = {}) => {
    if (!(context instanceof BaseAudioContext)) throw new TypeError(`Failed to construct '${node.constructor.name}': a BaseAudioContext is needed.`);
    const ctx = $(context), list = P[params] || extra.params || [];
    if (ctx.kept.length >= ctx.sweep_at) sweep(ctx);
    const flat = [];
    for (const [, v, lo = -MOST, hi = MOST] of list) flat.push(v, lo === -Infinity ? -ctx.sampleRate / 2 : lo, hi === Infinity ? ctx.sampleRate / 2 : hi);
    const id = audio('node', ctx.g, kind, extra.n || 1, new Float32Array(flat));
    if (id < 0) bad('NotSupportedError', 'There are too many audio nodes.');
    const s = Object.assign({ ctx, context, id, kind, numberOfInputs: 1, numberOfOutputs: 1, channelCount: 2, channelCountMode: 'max', channelInterpretation: 'speakers', params: {} }, extra);
    own.set(node, s);
    ctx.kept.push([id, new WeakRef(node)]);
    list.forEach((p, i) => { s.params[p[0]] = new AudioParam(key, node, id, i, p, ctx); if (SLOW.has(params)) $(s.params[p[0]]).automationRate = 'k-rate'; });
    const o = options === undefined || options === null ? {} : options;
    if (typeof o !== 'object' && typeof o !== 'function') throw new TypeError('The options must be an object.');
    for (const n of ['channelCount', 'channelCountMode', 'channelInterpretation']) if (o[n] !== undefined) node[n] = n === 'channelCount' ? o[n] : chosen(o[n], n === 'channelCountMode' ? MODES : WAYS);
    for (const [n] of list) if (o[n] !== undefined) s.params[n].value = o[n];
    return o;
  };
  const param = (C, ...names) => { for (const n of names) Object.defineProperty(C.prototype, n, { configurable: true, enumerable: true, get: { [n]() { return $(this).params[n]; } }[n] }); };
  // A setting kept here and told to the graph: `check` throws, or gives it as it's kept.
  const setting = (C, name, check, tell = (v) => v, called = name) => {
    Object.defineProperty(C.prototype, name, { configurable: true, enumerable: true, get() { return $(this)[name]; }, set(v) {
      const s = $(this);
      v = check(v, s);
      if (v === null) return;
      s[name] = v;
      audio('set', s.ctx.g, s.id, called, Number(tell(v)));
    } });
  };
  const given = (node, o, ...names) => { for (const n of names) if (o[n] !== undefined) node[n] = o[n]; };

  class AudioDestinationNode extends AudioNode {
    constructor(k, context, ctx, channels) {
      super(k);
      own.set(this, { ctx, context, id: 0, kind: 0, numberOfInputs: 1, numberOfOutputs: 0, channelCount: channels, channelCountMode: 'explicit', channelInterpretation: 'speakers',
                      params: {}, maxChannelCount: channels, most: channels, fixed: ctx.offline });
    }
  }
  readonly(AudioDestinationNode, ['maxChannelCount']);

  class AudioListener {
    constructor(k, ctx) {
      if (k !== key) throw new TypeError('Illegal constructor');
      const params = {};
      P.listener.forEach((p, i) => { params[p[0]] = new AudioParam(key, this, 1, i, p, ctx); });
      own.set(this, { params });
    }
    setPosition(x, y, z) { const p = $(this).params; p.positionX.value = x; p.positionY.value = y; p.positionZ.value = z; }
    setOrientation(x, y, z, a, b, c) { const p = $(this).params; p.forwardX.value = x; p.forwardY.value = y; p.forwardZ.value = z; p.upX.value = a; p.upY.value = b; p.upZ.value = c; }
  }
  param(AudioListener, ...P.listener.map((p) => p[0]));

  class AudioScheduledSourceNode extends AudioNode {
    start(when = 0) { begin(this, time(when, 'The start time')); }
    stop(when = 0) {
      const s = $(this);
      when = time(when, 'The stop time');
      if (!s.started) bad('InvalidStateError', "Cannot call stop without calling start first.");
      audio('stop', s.ctx.g, s.id, when);
    }
  }
  handlers(AudioScheduledSourceNode, 'ended');
  const begin = (node, when, offset = 0, length = -1) => {
    const s = $(node);
    if (s.started) bad('InvalidStateError', 'Cannot call start more than once.');
    s.started = true;
    s.ctx.playing.set(s.id, node);   // (till it has ended, whoever else has it)
    audio('start', s.ctx.g, s.id, when, offset, length);
    if (!s.ctx.offline && !s.ctx.held) wantSound(s.ctx);
  };

  class GainNode extends AudioNode { constructor(c, o) { super(key); born(this, c, 1, 'gain', o); } }
  param(GainNode, 'gain');

  class AudioBufferSourceNode extends AudioScheduledSourceNode {
    constructor(c, o) {
      super(key);
      o = born(this, c, 2, 'source', o, { numberOfInputs: 0, buffer: null, loop: false, loopStart: 0, loopEnd: 0 });
      given(this, o, 'buffer', 'loop', 'loopStart', 'loopEnd');
    }
    get buffer() { return $(this).buffer; }
    set buffer(b) {
      const s = $(this);
      if (b === undefined) b = null;
      if (b !== null && !(b instanceof AudioBuffer)) throw new TypeError("Failed to set the 'buffer' property on 'AudioBufferSourceNode': an AudioBuffer is needed.");
      if (b !== null && s.was_set) bad('InvalidStateError', 'Cannot set buffer to non-null after it has been already been set to a non-null buffer');
      s.buffer = b;
      if (b) s.was_set = true;
      if (s.started) take(s);
    }
    start(when = 0, offset = 0, duration) {
      const s = $(this);
      when = time(when, 'The start time'); offset = time(offset, 'The offset');
      const length = duration === undefined ? -1 : time(duration, 'The duration');
      if (s.started) bad('InvalidStateError', 'Cannot call start more than once.');
      take(s);
      begin(this, when, offset, length);
    }
  }
  const samples = (s, b, plain) => audio('samples', s.ctx.g, s.id, b ? b.sampleRate : 0, b ? $(b).data : [], plain);
  const take = (s) => samples(s, s.buffer, true);
  param(AudioBufferSourceNode, 'playbackRate', 'detune');
  setting(AudioBufferSourceNode, 'loop', (v) => !!v);
  setting(AudioBufferSourceNode, 'loopStart', (v) => number(v));
  setting(AudioBufferSourceNode, 'loopEnd', (v) => number(v));

  class PeriodicWave {
    constructor(context, o) {
      if (!(context instanceof BaseAudioContext)) throw new TypeError("Failed to construct 'PeriodicWave': a BaseAudioContext is needed.");
      o = o || {};
      let real = o.real && Float32Array.from(o.real), imag = o.imag && Float32Array.from(o.imag);
      if (!real && !imag) { real = new Float32Array(2); imag = new Float32Array([0, 1]); }
      real = real || new Float32Array(imag.length); imag = imag || new Float32Array(real.length);
      if (real.length !== imag.length || real.length < 2) bad('IndexSizeError', 'The real and imaginary parts must be as long, and two at least.');
      own.set(this, { ctx: $(context), real, imag, plain: !!o.disableNormalization });
    }
  }

  const SHAPES = ['sine', 'square', 'sawtooth', 'triangle'];
  class OscillatorNode extends AudioScheduledSourceNode {
    constructor(c, o) {
      super(key);
      o = born(this, c, 3, 'oscillator', o, { numberOfInputs: 0, type: 'sine' });
      if (o.type === 'custom' && !o.periodicWave) bad('InvalidStateError', 'A PeriodicWave must be given for the custom type.');
      if (o.periodicWave) this.setPeriodicWave(o.periodicWave);
      else if (o.type !== undefined) this.type = chosen(o.type, SHAPES);
    }
    setPeriodicWave(w) {
      const s = $(this);
      if (!(w instanceof PeriodicWave)) throw new TypeError('A PeriodicWave is needed.');
      const v = $(w);
      s.type = 'custom';
      audio('wave', s.ctx.g, s.id, v.real, v.imag, !v.plain);
    }
  }
  param(OscillatorNode, 'frequency', 'detune');
  setting(OscillatorNode, 'type', (v) => { if (v === 'custom') bad('InvalidStateError', "'type' cannot be set directly to 'custom'.  Use setPeriodicWave() to create a custom Oscillator type."); return among(v, SHAPES); }, (v) => SHAPES.indexOf(v));

  class ConstantSourceNode extends AudioScheduledSourceNode { constructor(c, o) { super(key); born(this, c, 4, 'constant', o, { numberOfInputs: 0 }); } }
  param(ConstantSourceNode, 'offset');

  const TWO = { channelCountMode: 'clamped-max', most: 2 };
  class StereoPannerNode extends AudioNode { constructor(c, o) { super(key); born(this, c, 5, 'pan', o, { ...TWO }); } }
  param(StereoPannerNode, 'pan');

  const FAR = ['linear', 'inverse', 'exponential'];
  class PannerNode extends AudioNode {
    constructor(c, o) {
      super(key);
      o = born(this, c, 6, 'panner', o, { ...TWO, panningModel: 'equalpower', distanceModel: 'inverse', refDistance: 1, maxDistance: 10000, rolloffFactor: 1,
                                          coneInnerAngle: 360, coneOuterAngle: 360, coneOuterGain: 0 });
      given(this, o, 'panningModel', 'distanceModel', 'refDistance', 'maxDistance', 'rolloffFactor', 'coneInnerAngle', 'coneOuterAngle', 'coneOuterGain');
    }
    get panningModel() { return $(this).panningModel; }
    set panningModel(v) { v = among(v, ['equalpower', 'HRTF']); if (v) $(this).panningModel = v; }   // (both by loudness here)
    setPosition(x, y, z) { const p = $(this).params; p.positionX.value = x; p.positionY.value = y; p.positionZ.value = z; }
    setOrientation(x, y, z) { const p = $(this).params; p.orientationX.value = x; p.orientationY.value = y; p.orientationZ.value = z; }
  }
  param(PannerNode, ...P.panner.map((p) => p[0]));
  const least = (n, what, open) => (v) => { v = number(v); if (v < n || (open && v === n)) throw new RangeError(`${what} can't be ${v}.`); return v; };
  setting(PannerNode, 'distanceModel', (v) => among(v, FAR), (v) => FAR.indexOf(v), 'distance');
  setting(PannerNode, 'refDistance', least(0, 'refDistance'));
  setting(PannerNode, 'maxDistance', least(0, 'maxDistance', true));
  setting(PannerNode, 'rolloffFactor', least(0, 'rolloffFactor'), undefined, 'rolloff');
  setting(PannerNode, 'coneInnerAngle', (v) => number(v), undefined, 'coneInner');
  setting(PannerNode, 'coneOuterAngle', (v) => number(v), undefined, 'coneOuter');
  setting(PannerNode, 'coneOuterGain', (v) => { v = number(v); if (v < 0 || v > 1) bad('InvalidStateError', 'coneOuterGain must be from 0 to 1.'); return v; }, undefined, 'coneGain');

  // A filter's effect at some frequencies.
  const response = (s, hz, gain, phase) => {
    for (const a of [hz, gain, phase]) if (!(a instanceof Float32Array)) throw new TypeError('Float32Arrays are needed.');
    if (hz.length !== gain.length || hz.length !== phase.length) bad('InvalidAccessError', 'The arrays must be as long.');
    audio('response', s.ctx.g, s.id, hz, gain, phase);
  };
  const FILTERS = ['lowpass', 'highpass', 'bandpass', 'lowshelf', 'highshelf', 'peaking', 'notch', 'allpass'];
  class BiquadFilterNode extends AudioNode {
    constructor(c, o) { super(key); o = born(this, c, 7, 'biquad', o, { type: 'lowpass' }); if (o.type !== undefined) this.type = chosen(o.type, FILTERS); }
    getFrequencyResponse(hz, gain, phase) { response($(this), hz, gain, phase); }
  }
  param(BiquadFilterNode, 'frequency', 'detune', 'Q', 'gain');
  setting(BiquadFilterNode, 'type', (v) => among(v, FILTERS), (v) => FILTERS.indexOf(v));

  class IIRFilterNode extends AudioNode {
    constructor(c, o) {
      super(key);
      if (!o || !o.feedforward || !o.feedback) throw new TypeError("Failed to construct 'IIRFilterNode': feedforward and feedback are needed.");
      const f = Float64Array.from(o.feedforward, (v) => number(v)), b = Float64Array.from(o.feedback, (v) => number(v));
      if (f.length < 1 || f.length > 20 || b.length < 1 || b.length > 20) bad('NotSupportedError', 'From 1 to 20 coefficients can be given.');
      if (b[0] === 0 || f.every((v) => v === 0)) bad('InvalidStateError', "The first feedback coefficient, or all of the others, can't be 0.");
      born(this, c, 8, '', o);
      const s = $(this);
      audio('filter', s.ctx.g, s.id, f, b);
    }
    getFrequencyResponse(hz, gain, phase) { response($(this), hz, gain, phase); }
  }

  class DelayNode extends AudioNode {
    constructor(c, o) {
      super(key);
      const most = o && o.maxDelayTime !== undefined ? number(o.maxDelayTime, 'The longest delay') : 1;
      if (most <= 0 || most >= 180) bad('NotSupportedError', 'The longest delay must be more than 0 and less than 180 seconds.');
      born(this, c, 9, '', o, { params: [['delayTime', 0, 0, most]] });
      const s = $(this);
      audio('set', s.ctx.g, s.id, 'maxDelay', most);
    }
  }
  param(DelayNode, 'delayTime');

  class ConvolverNode extends AudioNode {
    constructor(c, o) {
      super(key);
      o = born(this, c, 10, '', o, { ...TWO, buffer: null, normalize: true });
      if (o.disableNormalization) $(this).normalize = false;
      if (o.buffer !== undefined) this.buffer = o.buffer;
    }
    get buffer() { return $(this).buffer; }
    set buffer(b) {
      const s = $(this);
      if (b === undefined) b = null;
      if (b !== null && !(b instanceof AudioBuffer)) throw new TypeError("Failed to set the 'buffer' property on 'ConvolverNode': an AudioBuffer is needed.");
      if (b && ![1, 2, 4].includes(b.numberOfChannels)) bad('NotSupportedError', 'The buffer must have 1, 2 or 4 channels.');
      if (b && b.sampleRate !== Math.fround(s.ctx.sampleRate)) bad('NotSupportedError', "The buffer's sample rate must be the context's.");
      s.buffer = b;
      samples(s, b, !s.normalize);
    }
    get normalize() { return $(this).normalize; }
    set normalize(v) { $(this).normalize = !!v; }
  }

  class AnalyserNode extends AudioNode {
    constructor(c, o) {
      super(key);
      o = born(this, c, 11, '', o, { fftSize: 2048, minDecibels: -100, maxDecibels: -30, smoothingTimeConstant: 0.8 });
      if (o.minDecibels !== undefined && o.maxDecibels !== undefined && number(o.minDecibels) < number(o.maxDecibels)) $(this).minDecibels = -Infinity;
      given(this, o, 'fftSize', 'maxDecibels', 'minDecibels', 'smoothingTimeConstant');
    }
    get frequencyBinCount() { return $(this).fftSize / 2; }
    getFloatFrequencyData(a) { look(this, a, 2, Float32Array); }
    getByteFrequencyData(a) { look(this, a, 3, Uint8Array, Uint8ClampedArray); }
    getFloatTimeDomainData(a) { look(this, a, 0, Float32Array); }
    getByteTimeDomainData(a) { look(this, a, 1, Uint8Array, Uint8ClampedArray); }
  }
  const look = (node, a, what, ...kinds) => {
    const s = $(node);
    if (!kinds.some((K) => a instanceof K)) throw new TypeError(`A ${kinds[0].name} is needed.`);
    audio('look', s.ctx.g, s.id, what, a);
  };
  setting(AnalyserNode, 'fftSize', (v) => { v = whole(v); if (v < 32 || v > 32768 || (v & (v - 1))) bad('IndexSizeError', `The value provided (${v}) is not a power of two from 32 to 32768.`); return v; });
  setting(AnalyserNode, 'minDecibels', (v, s) => { v = number(v); if (v >= s.maxDecibels) bad('IndexSizeError', 'minDecibels must be less than maxDecibels.'); return v; });
  setting(AnalyserNode, 'maxDecibels', (v, s) => { v = number(v); if (v <= s.minDecibels) bad('IndexSizeError', 'maxDecibels must be more than minDecibels.'); return v; });
  setting(AnalyserNode, 'smoothingTimeConstant', (v) => { v = number(v); if (v < 0 || v > 1) bad('IndexSizeError', 'smoothingTimeConstant must be from 0 to 1.'); return v; }, undefined, 'smoothing');

  class DynamicsCompressorNode extends AudioNode {
    constructor(c, o) { super(key); born(this, c, 12, 'compressor', o, { ...TWO }); }
    get reduction() { const s = $(this); return audio('reduction', s.ctx.g, s.id); }
  }
  param(DynamicsCompressorNode, 'threshold', 'knee', 'ratio', 'attack', 'release');

  class WaveShaperNode extends AudioNode {
    constructor(c, o) { super(key); o = born(this, c, 13, '', o, { curve: null, oversample: 'none' }); given(this, o, 'curve', 'oversample'); }
    get curve() { return $(this).curve; }
    set curve(v) {
      const s = $(this);
      if (v === null || v === undefined) v = null;
      else {
        v = Float32Array.from(v);
        if (v.length < 2) bad('InvalidStateError', 'A curve needs two values at least.');
      }
      s.curve = v;
      audio('curve', s.ctx.g, s.id, v || new Float32Array(0));
    }
    get oversample() { return $(this).oversample; }
    set oversample(v) { v = among(v, ['none', '2x', '4x']); if (v) $(this).oversample = v; }
  }

  const count = (v, was) => { v = v === undefined ? was : whole(v); if (v < 1 || v > 32) bad('IndexSizeError', `The number of channels must be from 1 to 32, not ${v}.`); return v; };
  class ChannelSplitterNode extends AudioNode {
    constructor(c, o) {
      super(key);
      const n = count(o && o.numberOfOutputs, 6);
      born(this, c, 14, '', o, { n, numberOfOutputs: n, channelCount: n, channelCountMode: 'explicit', channelInterpretation: 'discrete' });
      $(this).fixed = true;
    }
  }
  class ChannelMergerNode extends AudioNode {
    constructor(c, o) { super(key); const n = count(o && o.numberOfInputs, 6); born(this, c, 15, '', o, { n, numberOfInputs: n, channelCount: 1, channelCountMode: 'explicit' }); $(this).fixed = true; }
  }

  class AudioProcessingEvent extends Event {
    constructor(type, o = {}) { super(type, o); own.set(this, { playbackTime: Number(o.playbackTime), inputBuffer: o.inputBuffer, outputBuffer: o.outputBuffer }); }
  }
  readonly(AudioProcessingEvent, ['playbackTime', 'inputBuffer', 'outputBuffer']);
  class ScriptProcessorNode extends AudioNode {
    constructor(k, c, size, inputs, outputs) {
      super(k);
      born(this, c, 16, '', undefined, { bufferSize: size, inputs, outputs, channelCount: inputs || 1, channelCountMode: 'explicit' });
      const s = $(this);
      for (const [n, v] of [['bufferSize', size], ['inputs', inputs], ['outputs', outputs], ['channelCount', inputs || 1], ['channelCountMode', 2]]) audio('set', s.ctx.g, s.id, n, v);
      s.fixed = true;
      s.ctx.scripts.set(s.id, this);
    }
  }
  readonly(ScriptProcessorNode, ['bufferSize']);
  handlers(ScriptProcessorNode, 'audioprocess');

  // (An element's own sound still goes straight to the speakers: this gives none.)
  class MediaElementAudioSourceNode extends AudioNode {
    constructor(c, o) {
      super(key);
      const e = o && o.mediaElement;
      if (typeof HTMLMediaElement !== 'function' || !(e instanceof HTMLMediaElement)) throw new TypeError("Failed to construct 'MediaElementAudioSourceNode': a media element is needed.");
      if (taken.has(e)) bad('InvalidStateError', 'HTMLMediaElement already connected previously to a different MediaElementSourceNode.');
      born(this, c, 18, '', undefined, { numberOfInputs: 0, mediaElement: e });
      taken.add(e);
    }
  }
  const taken = new WeakSet();
  readonly(MediaElementAudioSourceNode, ['mediaElement']);

  // ── Contexts ──
  const live = new Map();   // by its graph's number: those with something to tell
  class BaseAudioContext extends EventTarget {
    constructor(k) { super(); if (k !== key) throw new TypeError('Illegal constructor'); }
    get currentTime() { const s = $(this); return s.over ?? audio('now', s.g); }
    createBuffer(channels, length, sampleRate) { $(this); return new AudioBuffer({ numberOfChannels: channels, length, sampleRate }); }
    createBufferSource() { return new AudioBufferSourceNode(this); }
    createGain() { return new GainNode(this); }
    createOscillator() { return new OscillatorNode(this); }
    createConstantSource() { return new ConstantSourceNode(this); }
    createStereoPanner() { return new StereoPannerNode(this); }
    createPanner() { return new PannerNode(this); }
    createBiquadFilter() { return new BiquadFilterNode(this); }
    createIIRFilter(feedforward, feedback) { return new IIRFilterNode(this, { feedforward, feedback }); }
    createDelay(maxDelayTime = 1) { return new DelayNode(this, { maxDelayTime }); }
    createConvolver() { return new ConvolverNode(this); }
    createAnalyser() { return new AnalyserNode(this); }
    createDynamicsCompressor() { return new DynamicsCompressorNode(this); }
    createWaveShaper() { return new WaveShaperNode(this); }
    createChannelSplitter(numberOfOutputs) { return new ChannelSplitterNode(this, { numberOfOutputs }); }
    createChannelMerger(numberOfInputs) { return new ChannelMergerNode(this, { numberOfInputs }); }
    createPeriodicWave(real, imag, o) { return new PeriodicWave(this, { real, imag, disableNormalization: o && o.disableNormalization }); }
    createScriptProcessor(size = 0, inputs = 2, outputs = 2) {
      size = whole(size); inputs = whole(inputs); outputs = whole(outputs);
      if (size !== 0 && (size < 256 || size > 16384 || (size & (size - 1)))) bad('IndexSizeError', `The buffer size (${size}) must be 0 or a power of two from 256 to 16384.`);
      if (inputs > 32 || outputs > 32 || (!inputs && !outputs)) bad('IndexSizeError', 'The channels must be from 1 to 32.');
      return new ScriptProcessorNode(key, this, size || 2048, inputs, outputs);
    }
    decodeAudioData(data, done, failed) {
      const s = $(this);
      const p = (async () => {
        if (!(data instanceof ArrayBuffer)) throw new TypeError("Failed to execute 'decodeAudioData' on 'BaseAudioContext': parameter 1 is not of type 'ArrayBuffer'.");
        if (data.detached || spent.has(data)) throw err('DataCloneError', 'Cannot decode detached ArrayBuffer');
        const coming = audio('decode', s.g, data);   // (which takes the bytes: they're the page's no more)
        spent.add(data);
        const got = await coming;
        if (!got) throw err('EncodingError', 'Unable to decode audio data');
        return bufferOf(s.sampleRate, got.map((b) => new Float32Array(b)));
      })();
      if (typeof done === 'function' || typeof failed === 'function')
        p.then((b) => { if (typeof done === 'function') queueTask(() => done(b)); }, (e) => { if (typeof failed === 'function') queueTask(() => failed(e)); });
      return p;
    }
  }
  const spent = new WeakSet();
  readonly(BaseAudioContext, ['destination', 'sampleRate', 'listener', 'state']);
  handlers(BaseAudioContext, 'statechange');
  const rendered = [];   // offline ones that are done: their graphs go when nobody has them
  const context = (c, rate, channels, offline) => {
    for (let i = rendered.length; i-- > 0;) if (rendered[i][1].deref() === undefined) audio('close', rendered.splice(i, 1)[0][0]);
    const s = { g: audio('graph', rate, channels), sampleRate: rate, state: 'suspended', offline, playing: new Map(), scripts: new Map(), kept: [], sweep_at: 256 };
    own.set(c, s);
    s.me = c;
    s.destination = new AudioDestinationNode(key, c, s, channels);
    s.listener = new AudioListener(key, s);
    live.set(s.g, s);
    return s;
  };
  const becomes = (s, state) => {
    if (s.state === state) return;
    s.state = state;
    queueTask(() => s.me.dispatchEvent(new Event('statechange')));
  };
  const later = () => new Promise(queueTask);   // (after a change of state has been told)

  // Something to tell from the sound: what has ended, and blocks a ScriptProcessor is to make.
  const news = (g) => {
    const s = live.get(g);
    if (!s) return;
    for (const id of audio('ended', g)) {
      const node = s.playing.get(id);
      s.playing.delete(id);
      if (node) try { node.dispatchEvent(new Event('ended')); } catch (e) { reportError(e); }
    }
    for (const [id, at, input] of audio('blocks', g)) {
      const node = s.scripts.get(id), n = node && $(node);
      if (!node) continue;
      const inputBuffer = bufferOf(s.sampleRate, input.map((b) => new Float32Array(b)));
      const outputBuffer = bufferOf(s.sampleRate, Array.from({ length: n.outputs || 1 }, () => new Float32Array(n.bufferSize)));
      node.dispatchEvent(new AudioProcessingEvent('audioprocess', { playbackTime: at, inputBuffer, outputBuffer }));
      audio('answer', g, id, $(outputBuffer).data);
    }
  };
  audio('listen', news);

  // A page is heard once somebody has clicked or typed in it: what asked before that is
  // begun then.
  const waiting = new Set();
  const tried = () => { for (const s of [...waiting]) if (run(s)) waiting.delete(s); if (!waiting.size) for (const t of SIGNS) removeEventListener(t, tried, true); };
  const SIGNS = ['pointerdown', 'mousedown', 'pointerup', 'mouseup', 'keydown', 'click', 'touchend'];
  const run = (s) => {
    if (s.state === 'closed' || s.held) return true;
    if (s.state !== 'running') {
      if (!audio('run', s.g, true)) return false;
      becomes(s, 'running');
    }
    for (const ok of (s.asked || []).splice(0)) queueTask(ok);
    return true;
  };
  const wantSound = (s) => {
    if (run(s)) return;
    if (!waiting.size) for (const t of SIGNS) addEventListener(t, tried, true);
    waiting.add(s);
  };

  class AudioContext extends BaseAudioContext {
    constructor(o) {
      super(key);
      o = o === undefined || o === null ? {} : o;
      let rate = 44100;
      if (o.sampleRate !== undefined) {
        rate = number(o.sampleRate, 'The sample rate');
        if (rate < 3000 || rate > 768000) bad('NotSupportedError', `The hardware sample rate provided (${rate}) is outside the range [3000, 768000].`);
      }
      const s = context(this, rate, 2, false);
      s.asked = [];
      run(s);   // (if it may be heard already)
    }
    get baseLatency() { return 128 / $(this).sampleRate; }
    get outputLatency() { return $(this).state === 'running' ? 0.06 : 0; }
    getOutputTimestamp() {
      const s = $(this), now = audio('now', s.g);
      return { contextTime: Math.max(0, now - 0.06), performanceTime: s.state === 'running' ? performance.now() : 0 };
    }
    async resume() {
      const s = $(this);
      if (s.state === 'closed') bad('InvalidStateError', 'Cannot resume a closed AudioContext.');
      s.held = false;
      if (s.state === 'running') return;
      const p = new Promise((ok) => s.asked.push(ok));
      wantSound(s);
      await p;
    }
    async suspend() {
      const s = $(this);
      if (s.state === 'closed') bad('InvalidStateError', 'Cannot suspend a closed AudioContext.');
      s.held = true;
      waiting.delete(s);
      if (s.state === 'running') { audio('run', s.g, false); becomes(s, 'suspended'); await later(); }
    }
    async close() {
      const s = $(this);
      if (s.state === 'closed') bad('InvalidStateError', 'Cannot close a closed AudioContext.');
      waiting.delete(s);
      s.over = this.currentTime;
      audio('close', s.g);
      live.delete(s.g);
      s.playing.clear(); s.scripts.clear(); s.kept = [];
      becomes(s, 'closed');
      await later();
    }
    createMediaElementSource(mediaElement) { return new MediaElementAudioSourceNode(this, { mediaElement }); }
  }

  class OfflineAudioCompletionEvent extends Event {
    constructor(type, o) { super(type, o); own.set(this, { renderedBuffer: o && o.renderedBuffer }); }
  }
  readonly(OfflineAudioCompletionEvent, ['renderedBuffer']);
  class OfflineAudioContext extends BaseAudioContext {
    constructor(channels, length, rate) {
      super(key);
      if (channels && typeof channels === 'object') ({ numberOfChannels: channels = 1, length, sampleRate: rate } = channels);
      channels = whole(channels); length = whole(length); rate = number(rate, 'The sample rate');
      if (channels < 1 || channels > 32) bad('NotSupportedError', `The number of channels provided (${channels}) is outside the range [1, 32].`);
      if (length < 1) bad('NotSupportedError', 'The number of frames provided (0) is less than the minimum bound (1).');
      if (rate < 3000 || rate > 768000) bad('NotSupportedError', `The sample rate provided (${rate}) is outside the range [3000, 768000].`);
      if (length * Math.min(channels, 8) > 1e8) bad('NotSupportedError', `The number of frames provided (${length}) is more than there is room for.`);
      context(this, rate, Math.min(channels, 8), true).length = length;
    }
    async startRendering() {
      const s = $(this);
      if (s.rendered) bad('InvalidStateError', 'cannot call startRendering more than once');
      s.rendered = true;
      becomes(s, 'running');
      let left = s.length;
      while ((left = audio('render', s.g, left)) > 0) await later();   // (a little at a time)
      const b = bufferOf(s.sampleRate, audio('rendered', s.g).map((d) => new Float32Array(d)));
      news(s.g);   // (what ended in it)
      s.playing.clear();
      live.delete(s.g);
      rendered.push([s.g, new WeakRef(this)]);
      becomes(s, 'closed');
      queueTask(() => this.dispatchEvent(new OfflineAudioCompletionEvent('complete', { renderedBuffer: b })));
      return b;
    }
    async suspend() { bad('NotSupportedError', 'An OfflineAudioContext is not suspended here.'); }
    async resume() { if (!$(this).rendered || this.state === 'closed') bad('InvalidStateError', 'It is not being rendered.'); }
  }
  readonly(OfflineAudioContext, ['length']);
  handlers(OfflineAudioContext, 'complete');

  const all = { AnalyserNode, AudioBuffer, AudioBufferSourceNode, AudioContext, AudioDestinationNode, AudioListener, AudioNode, AudioParam, AudioProcessingEvent, AudioScheduledSourceNode,
                BaseAudioContext, BiquadFilterNode, ChannelMergerNode, ChannelSplitterNode, ConstantSourceNode, ConvolverNode, DelayNode, DynamicsCompressorNode, GainNode, IIRFilterNode,
                MediaElementAudioSourceNode, OfflineAudioCompletionEvent, OfflineAudioContext, OscillatorNode, PannerNode, PeriodicWave, ScriptProcessorNode, StereoPannerNode, WaveShaperNode };
  for (const [name, C] of Object.entries(all)) {
    Object.defineProperty(C.prototype, Symbol.toStringTag, { value: name, configurable: true });
    // (What a class defines isn't enumerable, and an interface's members are.)
    for (const k of Object.getOwnPropertyNames(C.prototype)) if (k !== 'constructor') { const d = Object.getOwnPropertyDescriptor(C.prototype, k); if (d.configurable) { d.enumerable = true; Object.defineProperty(C.prototype, k, d); } }
  }
  all.webkitAudioContext = AudioContext;
  all.webkitOfflineAudioContext = OfflineAudioContext;
  return all;
})
)JS";
}  // namespace fbx::xweb
