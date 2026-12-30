#include "xweb/web_audio.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <deque>
#include <limits>
#include <map>
#include <numbers>
#include <unordered_map>

namespace fbx::xweb {
namespace {

constexpr size_t kQ = AudioGraph::kQuantum;
constexpr double kPi = std::numbers::pi;
constexpr size_t kMaxNodes = 20000;
constexpr size_t kMaxEvents = 20000;   // a parameter's, waiting

using Quantum = std::array<float, kQ>;

// Sound on its way from one node to another.
struct Bus {
    std::vector<Quantum> ch{1};
    bool silent = true;
    [[nodiscard]] int channels() const noexcept { return static_cast<int>(ch.size()); }
    void clear(int n) {
        ch.resize(static_cast<size_t>(std::clamp(n, 1, AudioGraph::kMaxChannels)));
        for (auto& c : ch) c.fill(0);
        silent = true;
    }
};

// `from` added to `to`, as the standard has more or fewer speakers made of others.
void mixInto(Bus& to, const Bus& from, bool discrete) {
    if (from.silent) return;
    const int m = from.channels(), n = to.channels();
    const auto add = [&](int t, int f, float k) {
        const Quantum& a = from.ch[static_cast<size_t>(f)];
        Quantum& b = to.ch[static_cast<size_t>(t)];
        for (size_t i = 0; i < kQ; ++i) b[i] += a[i] * k;
    };
    to.silent = false;
    constexpr float kHalf = 0.5f, kRoot = 0.70710678f;
    if (!discrete && m != n) {
        if (m == 1 && (n == 2 || n == 4)) return add(0, 0, 1), add(1, 0, 1);
        if (m == 1 && n == 6) return add(2, 0, 1);
        if (m == 2 && n == 1) return add(0, 0, kHalf), add(0, 1, kHalf);
        if (m == 4 && n == 1) { for (int c = 0; c < 4; ++c) add(0, c, 0.25f); return; }
        if (m == 4 && n == 2) return add(0, 0, kHalf), add(0, 2, kHalf), add(1, 1, kHalf), add(1, 3, kHalf);
        if (m == 4 && n == 6) return add(0, 0, 1), add(1, 1, 1), add(4, 2, 1), add(5, 3, 1);
        if (m == 6 && n == 1) return add(0, 0, kRoot), add(0, 1, kRoot), add(0, 2, 1), add(0, 4, kHalf), add(0, 5, kHalf);
        if (m == 6 && n == 2) return add(0, 0, 1), add(0, 2, kRoot), add(0, 4, kRoot), add(1, 1, 1), add(1, 2, kRoot), add(1, 5, kRoot);
        if (m == 6 && n == 4) return add(0, 0, 1), add(0, 2, kRoot), add(1, 1, 1), add(1, 2, kRoot), add(2, 4, 1), add(3, 5, 1);
    }
    for (int c = 0; c < std::min(m, n); ++c) add(c, c, 1);
}

// A fast Fourier transform of 2^k numbers.
class Fft {
public:
    explicit Fft(size_t n) : n_(n), turn_(n), place_(n) {
        for (size_t i = 0; i < n; ++i) {
            const double a = -2 * kPi * static_cast<double>(i) / static_cast<double>(n);
            turn_[i] = {static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a))};
        }
        for (size_t i = 0, j = 0; i < n; ++i) {
            place_[i] = static_cast<uint32_t>(j);
            size_t bit = n >> 1;
            for (; bit && (j & bit); bit >>= 1) j ^= bit;
            j |= bit;
        }
    }
    // (Back: not divided by n.)
    void run(std::vector<std::complex<float>>& v, bool back) const {
        for (size_t i = 0; i < n_; ++i)
            if (place_[i] > i) std::swap(v[i], v[place_[i]]);
        for (size_t half = 1; half < n_; half <<= 1) {
            const size_t step = n_ / (2 * half);
            for (size_t at = 0; at < n_; at += 2 * half)
                for (size_t k = 0; k < half; ++k) {
                    const float wr = turn_[k * step].real(), wi = back ? -turn_[k * step].imag() : turn_[k * step].imag();
                    std::complex<float>&a = v[at + k], &b = v[at + k + half];
                    const float br = b.real() * wr - b.imag() * wi, bi = b.real() * wi + b.imag() * wr;
                    b = {a.real() - br, a.imag() - bi};
                    a = {a.real() + br, a.imag() + bi};
                }
        }
    }
    static const Fft& of(size_t n) {
        static std::mutex mu;
        static std::map<size_t, std::unique_ptr<Fft>> made;
        const std::lock_guard lock(mu);
        auto& f = made[n];
        if (!f) f = std::make_unique<Fft>(n);
        return *f;
    }

private:
    size_t n_;
    std::vector<std::complex<float>> turn_;
    std::vector<uint32_t> place_;
};

// One turn of a wave, and it again with fewer and fewer of its overtones, for higher notes
// (those past half the rate would be heard as other notes).
struct Wave {
    static constexpr size_t kSize = 4096, kTables = 12;
    std::array<std::vector<float>, kTables> tables;   // the first kSize / 2 >> t overtones each

    Wave(std::span<const float> real, std::span<const float> imag, bool normalize) {
        float scale = 1;
        const Fft& fft = Fft::of(kSize);
        std::vector<std::complex<float>> v(kSize);
        for (size_t t = 0; t < kTables; ++t) {
            std::ranges::fill(v, std::complex<float>{});
            const size_t most = std::min(kSize / 2 >> t, std::min(real.size(), imag.size()) - 1);
            for (size_t k = 1; k <= most && k < kSize / 2; ++k) v[k] = {real[k], -imag[k]};   // (its real part: a cos + b sin)
            fft.run(v, true);
            if (t == 0 && normalize) {
                float top = 0;
                for (const auto& c : v) top = std::max(top, std::abs(c.real()));
                if (top > 0) scale = 1 / top;
            }
            tables[t].resize(kSize + 1);
            for (size_t i = 0; i < kSize; ++i) tables[t][i] = v[i].real() * scale;
            tables[t][kSize] = tables[t][0];
        }
    }
    // The table for a note of this many overtones below half the rate.
    [[nodiscard]] const std::vector<float>& below(double overtones) const {
        size_t t = 0;
        while (t + 1 < kTables && static_cast<double>(kSize / 2 >> t) > overtones) ++t;
        return tables[t];
    }
    // 1 square, 2 sawtooth, 3 triangle.
    static const std::shared_ptr<const Wave>& standard(int type) {
        static std::mutex mu;
        static std::array<std::shared_ptr<const Wave>, 4> made;
        const std::lock_guard lock(mu);
        auto& w = made[static_cast<size_t>(std::clamp(type, 1, 3))];
        if (!w) {
            std::vector<float> re(kSize / 2), im(kSize / 2);
            for (size_t k = 1; k < im.size(); ++k) {
                const double n = static_cast<double>(k), odd = k % 2 ? 1 : 0;
                im[k] = static_cast<float>(type == 1 ? odd * 4 / (n * kPi) : type == 2 ? (k % 2 ? 2 : -2) / (n * kPi)
                                                     : odd * (k % 4 == 1 ? 8 : -8) / (kPi * kPi * n * n));
            }
            w = std::make_shared<Wave>(re, im, true);
        }
        return w;
    }
};

// A filter's numbers (a0 is 1).
struct Coefficients { double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0; };

// By the standard's formulas; `type` as BiquadFilterType lists them.
Coefficients biquad(int type, double hz, double detune, double q, double gain, double rate) {
    const double nyquist = rate / 2;
    const double f = std::clamp(detune == 0 ? hz : hz * std::exp2(detune / 1200), 0.0, nyquist);
    const double w = 2 * kPi * f / rate, c = std::cos(w), s = std::sin(w), A = std::pow(10, gain / 40);
    const double lin = std::max(std::abs(q), 1e-4), aq = s / (2 * lin), aqdb = s / (2 * std::pow(10, q / 20));
    const double as = s / 2 * std::numbers::sqrt2, root = 2 * as * std::sqrt(A);
    double b0 = 1, b1 = 0, b2 = 0, a0 = 1, a1 = 0, a2 = 0;
    switch (type) {
        case 0: b0 = b2 = (1 - c) / 2, b1 = 1 - c, a0 = 1 + aqdb, a1 = -2 * c, a2 = 1 - aqdb; break;             // lowpass
        case 1: b0 = b2 = (1 + c) / 2, b1 = -(1 + c), a0 = 1 + aqdb, a1 = -2 * c, a2 = 1 - aqdb; break;          // highpass
        case 2: b0 = aq, b1 = 0, b2 = -aq, a0 = 1 + aq, a1 = -2 * c, a2 = 1 - aq; break;                         // bandpass
        case 3:                                                                                                  // lowshelf
            b0 = A * ((A + 1) - (A - 1) * c + root), b1 = 2 * A * ((A - 1) - (A + 1) * c), b2 = A * ((A + 1) - (A - 1) * c - root);
            a0 = (A + 1) + (A - 1) * c + root, a1 = -2 * ((A - 1) + (A + 1) * c), a2 = (A + 1) + (A - 1) * c - root;
            break;
        case 4:                                                                                                  // highshelf
            b0 = A * ((A + 1) + (A - 1) * c + root), b1 = -2 * A * ((A - 1) + (A + 1) * c), b2 = A * ((A + 1) + (A - 1) * c - root);
            a0 = (A + 1) - (A - 1) * c + root, a1 = 2 * ((A - 1) - (A + 1) * c), a2 = (A + 1) - (A - 1) * c - root;
            break;
        case 5: b0 = 1 + aq * A, b1 = -2 * c, b2 = 1 - aq * A, a0 = 1 + aq / A, a1 = -2 * c, a2 = 1 - aq / A; break;   // peaking
        case 6: b0 = 1, b1 = -2 * c, b2 = 1, a0 = 1 + aq, a1 = -2 * c, a2 = 1 - aq; break;                       // notch
        default: b0 = 1 - aq, b1 = -2 * c, b2 = 1 + aq, a0 = 1 + aq, a1 = -2 * c, a2 = 1 - aq; break;            // allpass
    }
    return {b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
}

// Sound convolved with an echo's, a part at a time: its first 1024 frames by blocks of 128, so
// nothing's late, the rest by blocks of 1024, so a long one costs little.
class Echo {
public:
    explicit Echo(std::span<const float> h) : near_(kQ, h.subspan(0, std::min(h.size(), kFar))) {
        if (h.size() > kFar) far_ = std::make_unique<Part>(kFar, h.subspan(kFar)), gathered_.reserve(kFar), late_.assign(kFar, 0);
    }
    void run(const float* in, float* add) {
        Quantum out;
        near_.run(in, out.data());
        for (size_t i = 0; i < kQ; ++i) add[i] += out[i];
        if (!far_) return;
        for (size_t i = 0; i < kQ; ++i) add[i] += late_[gathered_.size() + i];
        gathered_.insert(gathered_.end(), in, in + kQ);
        if (gathered_.size() == kFar) {
            far_->run(gathered_.data(), late_.data());
            gathered_.clear();
        }
    }

private:
    static constexpr size_t kFar = 1024;
    struct Part {
        size_t n;   // a block's frames
        const Fft& fft;
        std::vector<std::vector<std::complex<float>>> h, heard;   // spectra: the echo's parts; the last blocks'
        std::vector<float> last;
        std::vector<std::complex<float>> work;
        size_t at = 0;

        Part(size_t block, std::span<const float> ir) : n(block), fft(Fft::of(2 * block)), last(block, 0), work(2 * block) {
            for (size_t from = 0; from < ir.size(); from += n) {
                std::vector<std::complex<float>> v(2 * n);
                for (size_t i = 0; i < n && from + i < ir.size(); ++i) v[i] = ir[from + i];
                fft.run(v, false);
                v.resize(n + 1);
                h.push_back(std::move(v));
            }
            heard.assign(h.size(), std::vector<std::complex<float>>(n + 1));
        }
        void run(const float* in, float* out) {
            for (size_t i = 0; i < n; ++i) work[i] = last[i], work[n + i] = in[i];
            std::copy_n(in, n, last.begin());
            fft.run(work, false);
            std::copy_n(work.begin(), n + 1, heard[at].begin());
            std::vector<std::complex<float>>& sum = work;
            std::fill(sum.begin(), sum.end(), std::complex<float>{});
            for (size_t p = 0; p < h.size(); ++p) {
                const auto* x = reinterpret_cast<const float*>(heard[(at + h.size() - p) % h.size()].data());
                const auto* y = reinterpret_cast<const float*>(h[p].data());
                auto* z = reinterpret_cast<float*>(sum.data());
                for (size_t k = 0; k <= n; ++k) {
                    z[2 * k] += x[2 * k] * y[2 * k] - x[2 * k + 1] * y[2 * k + 1];
                    z[2 * k + 1] += x[2 * k] * y[2 * k + 1] + x[2 * k + 1] * y[2 * k];
                }
            }
            for (size_t k = 1; k < n; ++k) sum[2 * n - k] = std::conj(sum[k]);
            fft.run(sum, true);
            const float scale = 1.0f / static_cast<float>(2 * n);
            for (size_t i = 0; i < n; ++i) out[i] = sum[n + i].real() * scale;
            at = (at + 1) % h.size();
        }
    };
    Part near_;
    std::unique_ptr<Part> far_;
    std::vector<float> gathered_, late_;
};

// How loud an echo is made, that any sounds about as loud with it as without (the standard's).
float echoScale(const SoundSamples& s) {
    double power = 0;
    for (const auto& c : s.channels)
        for (const float v : c) power += static_cast<double>(v) * v;
    power = std::sqrt(power / (static_cast<double>(s.channels.size()) * static_cast<double>(s.frames())));
    if (!std::isfinite(power) || power < 0.000125) power = 0.000125;
    double scale = 1 / power * 0.00125 * (44100 / static_cast<double>(s.rate));
    if (s.channels.size() == 4) scale *= 0.5;
    return static_cast<float>(scale);
}

// An AudioParam: its value, and how it's to change.
struct Event {
    AudioGraph::Change how;
    double at, value;
    double extra = 0;   // Target: the time constant; Curve: how long
    std::vector<float> curve;
    double until = std::numeric_limits<double>::infinity();   // a curve cut off there (cancelAndHoldAtTime)
};
struct Link {
    std::shared_ptr<AudioGraph::Node> from;
    int output = 0;
};

struct Param {
    AudioGraph::ParamSpec spec;
    float value;
    std::deque<Event> events;   // by time; the first is under way if `begun`
    bool begun = false;
    double before = 0;          // its value just before that one
    std::vector<Link> inputs;
    Quantum now{};              // this quantum's
    bool steady = true;         // all of them the same

    explicit Param(AudioGraph::ParamSpec s) : spec(s), value(s.value) {}

    static double curveAt(const Event& e, double t) {
        const double n = static_cast<double>(e.curve.size() - 1);
        const double p = e.extra > 0 ? std::clamp((std::min(t, e.until) - e.at) / e.extra, 0.0, 1.0) * n : n;
        const auto k = static_cast<size_t>(p);
        if (k + 1 >= e.curve.size()) return e.curve.back();
        return e.curve[k] + (e.curve[k + 1] - e.curve[k]) * (p - static_cast<double>(k));
    }
    // What it is at `t`, before the next event's time.
    [[nodiscard]] double as(double t) const {
        const Event* cur = begun ? &events.front() : nullptr;
        const size_t n = begun ? 1 : 0;
        const Event* next = n < events.size() ? &events[n] : nullptr;
        if (cur && next && (next->how == AudioGraph::Change::Linear || next->how == AudioGraph::Change::Exponential)) {
            const bool curve = cur->how == AudioGraph::Change::Curve;
            const double from = curve ? cur->at + cur->extra : cur->at;
            const double v0 = curve ? cur->curve.back() : cur->how == AudioGraph::Change::Target ? before : cur->value;
            if (t >= from) {
                if (next->at <= from) return next->value;
                const double part = std::min(1.0, (t - from) / (next->at - from));
                if (next->how == AudioGraph::Change::Linear) return v0 + (next->value - v0) * part;
                return v0 * next->value <= 0 ? v0 : v0 * std::pow(next->value / v0, part);
            }
        }
        if (!cur) return value;
        if (cur->how == AudioGraph::Change::Target) return cur->extra <= 0 ? cur->value : cur->value + (before - cur->value) * std::exp((cur->at - t) / cur->extra);
        if (cur->how == AudioGraph::Change::Curve) return curveAt(*cur, t);
        return cur->value;
    }
    double at(double t) {
        for (size_t n; (n = begun ? 1 : 0) < events.size() && events[n].at <= t;) {
            const double was = as(events[n].at);
            if (begun) events.pop_front();
            begun = true;
            before = was;
        }
        const double v = as(t);
        value = static_cast<float>(v);
        return v;
    }
    // That it stays as it is till `t`.
    [[nodiscard]] bool still(double from, double t) const {
        const size_t n = begun ? 1 : 0;
        if (n < events.size() && (events[n].at <= t || events[n].how == AudioGraph::Change::Linear || events[n].how == AudioGraph::Change::Exponential)) return false;
        if (!begun) return true;
        const Event& e = events.front();
        if (e.how == AudioGraph::Change::Target) return e.extra <= 0;
        return e.how != AudioGraph::Change::Curve || from > std::min(e.at + e.extra, e.until);
    }
    void compute(double t, double step) {
        if (events.empty() || still(t, t + step * static_cast<double>(kQ))) {
            now.fill(static_cast<float>(events.empty() ? value : at(t)));
            steady = true;
        } else {
            for (size_t i = 0; i < kQ; ++i) now[i] = static_cast<float>(at(t + step * static_cast<double>(i)));
            steady = false;
            // (All but there: there.)
            if (begun && events.front().how == AudioGraph::Change::Target && std::abs(value - events.front().value) < 1e-7) events.front().extra = 0;
        }
    }
    void settle() {
        for (float& v : now) v = std::isfinite(v) ? std::clamp(v, spec.least, spec.most) : spec.value;
    }
    void insert(Event e, double t) {
        if (events.size() >= kMaxEvents) return;
        e.at = std::max(e.at, t);
        const bool ramp = e.how == AudioGraph::Change::Linear || e.how == AudioGraph::Change::Exponential;
        // A ramp goes on from what there is: now's value, if nothing comes before it, or if
        // it's on its way to a target.
        const auto spot = [&](double when) { return std::ranges::find_if(events.begin() + (begun ? 1 : 0), events.end(), [&](const Event& o) { return o.at > when; }); };
        if (ramp && spot(e.at) == events.begin()) {
            events.push_front(Event{AudioGraph::Change::Set, t, value, 0, {}});
            before = value;
            begun = true;
        } else if (ramp && begun && events.front().how == AudioGraph::Change::Target && spot(e.at) == events.begin() + 1) {
            const double v = as(t);
            events.front() = Event{AudioGraph::Change::Set, t, v, 0, {}};
        }
        const auto where = spot(e.at);
        if (where != events.begin() && std::prev(where)->at == e.at && std::prev(where)->how == e.how && !(begun && std::prev(where) == events.begin()))
            *std::prev(where) = std::move(e);
        else events.insert(where, std::move(e));
    }
    void cancel(double t, double now_at, bool hold) {
        t = std::max(t, now_at);
        double held = 0;
        if (hold) {
            Param copy = *this;
            held = copy.at(t);
        }
        const size_t first = begun ? 1 : 0;
        const auto from = std::ranges::find_if(events.begin() + static_cast<ptrdiff_t>(first), events.end(), [&](const Event& o) { return hold ? o.at > t : o.at >= t; });
        const bool ramp = hold && from != events.end() && (from->how == AudioGraph::Change::Linear || from->how == AudioGraph::Change::Exponential);
        const auto how = ramp ? from->how : AudioGraph::Change::Set;
        events.erase(from, events.end());
        // (A curve it falls in goes too.)
        if (!events.empty() && events.back().how == AudioGraph::Change::Curve && t < events.back().at + events.back().extra) {
            if (hold) return void(events.back().until = t);
            events.pop_back();
            if (events.empty()) begun = false;
        }
        if (hold && !events.empty()) events.push_back(Event{how, t, held, 0, {}});
    }
};

// Where a sound's heard, from how far to the left or right it is (-1..1).
void panned(const Bus& in, Bus& out, const auto& pan, const auto& gain) {
    out.clear(2);
    if (in.silent) return;
    out.silent = false;
    const bool stereo = in.channels() > 1;
    const Quantum &l = in.ch[0], &r = in.ch[stereo ? 1 : 0];
    float was = 2, c = 1, s = 0;
    for (size_t i = 0; i < kQ; ++i) {
        const float p = std::clamp(static_cast<float>(pan(i)), -1.0f, 1.0f);
        if (p != was) {
            const float x = stereo ? (p <= 0 ? p + 1 : p) : (p + 1) / 2;
            c = std::cos(x * static_cast<float>(kPi / 2));
            s = std::sin(x * static_cast<float>(kPi / 2));
            was = p;
        }
        const float g = static_cast<float>(gain(i));
        if (!stereo) out.ch[0][i] = l[i] * c * g, out.ch[1][i] = l[i] * s * g;
        else if (p <= 0) out.ch[0][i] = (l[i] + r[i] * c) * g, out.ch[1][i] = r[i] * s * g;
        else out.ch[0][i] = l[i] * c * g, out.ch[1][i] = (r[i] + l[i] * s) * g;
    }
}

struct Vec {
    double x = 0, y = 0, z = 0;
    [[nodiscard]] double dot(const Vec& o) const { return x * o.x + y * o.y + z * o.z; }
    [[nodiscard]] double size() const { return std::sqrt(dot(*this)); }
    [[nodiscard]] Vec minus(const Vec& o, double k = 1) const { return {x - o.x * k, y - o.y * k, z - o.z * k}; }
    [[nodiscard]] Vec cross(const Vec& o) const { return {y * o.z - z * o.y, z * o.x - x * o.z, x * o.y - y * o.x}; }
    [[nodiscard]] Vec unit() const { const double n = size(); return n > 0 ? Vec{x / n, y / n, z / n} : *this; }
};

}  // namespace

struct AudioGraph::Node : std::enable_shared_from_this<AudioGraph::Node> {
    Kind kind;
    int id = 0;
    bool held = true;           // the page may still reach it
    std::vector<Param> params;
    std::vector<std::vector<Link>> inputs{1};
    std::vector<Bus> out{1};
    uint64_t done_at = 0;       // the last quantum it's been worked out in
    bool busy = false;          // being worked out now
    bool in_loop = false;       // a delay whose output comes round to it
    int channel_count = 2, channel_mode = 0;
    bool discrete = false;
    int type = 0;
    size_t quiet = 0;           // quanta since there was anything to hear

    // A source's.
    bool started = false, finished = false;
    double start_at = 0, stop_at = std::numeric_limits<double>::infinity();
    std::shared_ptr<const SoundSamples> samples;
    bool loop = false, going = false;
    double loop_start = 0, loop_end = 0, offset = 0, length = -1, place = 0, played = 0;
    std::shared_ptr<const Wave> wave;
    double phase = 0;

    // Filters'.
    struct Memory { double x1 = 0, x2 = 0, y1 = 0, y2 = 0; };
    std::array<Memory, kMaxChannels> memory{};
    std::vector<double> forward, back;
    std::vector<std::vector<double>> iir;

    // A delay's, an analyser's.
    double max_delay = 1;
    std::vector<std::vector<float>> ring;
    size_t ring_at = 0;
    int ring_channels = 1;
    size_t fft_size = 2048;
    double smoothing = 0.8, min_db = -100, max_db = -30;
    std::vector<float> smoothed;
    uint64_t looked_at = 0;

    // A convolver's: the echo for each pair (input, output).
    struct Pair { int in, out; std::unique_ptr<Echo> echo; };
    std::vector<Pair> echoes;
    size_t tail = 0;

    std::vector<float> curve;

    // A panner's.
    int distance = 1;
    double ref = 1, farthest = 10000, rolloff = 1, cone_inner = 360, cone_outer = 360, cone_gain = 0;
    double last_pan = 0, last_gain = -1;

    // A compressor's.
    double reduced = 0;
    std::array<std::vector<float>, 2> ahead;
    size_t ahead_at = 0;

    // A ScriptProcessor's.
    size_t block = 0;
    int script_in = 2, script_out = 2;
    std::vector<std::vector<float>> collecting;
    std::deque<std::vector<std::vector<float>>> made;
    size_t made_at = 0;

    explicit Node(Kind k) : kind(k) {}
    [[nodiscard]] bool source() const { return kind == Kind::Buffer || kind == Kind::Oscillator || kind == Kind::Constant; }
};

struct AudioGraph::State {
    mutable std::mutex mu;
    std::unordered_map<int, std::shared_ptr<Node>> held;   // those the page may reach
    std::vector<std::weak_ptr<Node>> all, alone;           // `alone`: worked out though nothing's asking (sources, analysers)
    std::shared_ptr<Node> destination, listener;
    int next = 0;
    uint64_t quanta = 0;
    double rate = 44100;
    std::vector<int> ended;
    std::vector<Block> blocks;
    bool said = false;
    std::vector<float> left, right;   // for fill(): what's been made at our rate, not gone yet
    double left_at = 0;

    [[nodiscard]] double now() const { return static_cast<double>(quanta * kQ) / rate; }
    [[nodiscard]] Node* find(int id) const {
        const auto it = held.find(id);
        return it == held.end() ? nullptr : it->second.get();
    }
    [[nodiscard]] Param* param(int node, int i) const {
        Node* n = find(node);
        return n && i >= 0 && static_cast<size_t>(i) < n->params.size() ? &n->params[static_cast<size_t>(i)] : nullptr;
    }

    void work(Node& n);
    void process(Node& n, std::vector<Bus>& in);
    void playBuffer(Node& n);
    void playWave(Node& n);
    void compress(Node& n, const Bus& in);
    void place(Node& n, const Bus& in);
    void script(Node& n, const Bus& in);
    void writeRing(Node& n, const Bus& in, size_t size);
    void readDelay(Node& n, bool early);
    // Frames of this quantum in which a source plays: [first, second).
    std::pair<size_t, size_t> playing(Node& n);
    void finish(Node& n) {
        if (std::exchange(n.finished, true)) return;
        ended.push_back(n.id);
        said = true;
    }
    // Whether nothing more is to come from it, ever.
    [[nodiscard]] bool gone(const Node& n) const {
        if (n.finished) return true;
        if (n.held || n.source()) return n.held ? false : !n.started;
        if (n.kind == Kind::Destination) return false;
        for (const auto& i : n.inputs)
            if (!i.empty()) return false;
        return n.quiet > n.tail + 1;
    }
    void collect(std::vector<Link>& links, Bus& to, int mode, int count, bool discrete);
    void findLoops();
    bool joined = false;                          // the connections have changed
    std::vector<std::shared_ptr<Node>> later;     // delays in loops: given out before what comes in is there
};

AudioGraph::AudioGraph(double rate, int channels) : s_(std::make_unique<State>()), rate_(rate) {
    s_->rate = rate;
    (void)add(Kind::Destination, {});
    s_->destination = s_->held.at(0);
    s_->destination->channel_count = std::clamp(channels, 1, kMaxChannels);
    s_->destination->channel_mode = 2;
    (void)add(Kind::Listener, {{0}, {0}, {0}, {0}, {0}, {-1}, {0}, {1}, {0}});
    s_->listener = s_->held.at(1);
}

AudioGraph::~AudioGraph() {
    // (Loops of nodes hold each other.)
    for (const auto& w : s_->all)
        if (const auto n = w.lock()) {
            n->inputs.clear();
            for (Param& p : n->params) p.inputs.clear();
        }
}

int AudioGraph::add(Kind kind, const std::vector<ParamSpec>& params, int count) {
    auto n = std::make_shared<Node>(kind);
    for (const ParamSpec& p : params) n->params.emplace_back(p);
    const auto many = static_cast<size_t>(std::clamp(count, 1, 32));
    if (kind == Kind::Splitter) n->out.resize(many), n->discrete = true, n->channel_mode = 2, n->channel_count = std::min(count, kMaxChannels);
    if (kind == Kind::Merger) n->inputs.resize(many), n->channel_count = 1, n->channel_mode = 2;
    if (kind == Kind::Panner || kind == Kind::StereoPan || kind == Kind::Compressor || kind == Kind::Convolver) n->channel_mode = 1;
    if (kind == Kind::Analyser) n->ring.assign(1, std::vector<float>(32768 + kQ, 0));
    if (kind == Kind::Compressor)
        for (auto& a : n->ahead) a.assign(static_cast<size_t>(rate_ * 0.006), 0);
    if (kind == Kind::Biquad || kind == Kind::Iir) n->tail = static_cast<size_t>(rate_) / kQ;
    const std::lock_guard lock(s_->mu);
    if (s_->all.size() > kMaxNodes) {
        std::erase_if(s_->all, [](const auto& w) { return w.expired(); });
        if (s_->all.size() > kMaxNodes) return -1;
    }
    n->id = s_->next++;
    s_->held[n->id] = n;
    s_->all.push_back(n);
    if (n->source() || kind == Kind::Analyser) s_->alone.push_back(n);
    return n->id;
}

void AudioGraph::letGo(int node) {
    const std::lock_guard lock(s_->mu);
    if (node < 2) return;
    if (const auto it = s_->held.find(node); it != s_->held.end()) {
        it->second->held = false;
        s_->held.erase(it);
    }
}

size_t AudioGraph::size() const {
    const std::lock_guard lock(s_->mu);
    return static_cast<size_t>(std::ranges::count_if(s_->all, [](const auto& w) { return !w.expired(); }));
}

bool AudioGraph::connect(int from, int output, int to, int input) {
    const std::lock_guard lock(s_->mu);
    const auto a = s_->held.find(from), b = s_->held.find(to);
    if (a == s_->held.end() || b == s_->held.end() || output < 0 || input < 0 || static_cast<size_t>(output) >= a->second->out.size() ||
        static_cast<size_t>(input) >= b->second->inputs.size())
        return false;
    auto& links = b->second->inputs[static_cast<size_t>(input)];
    if (std::ranges::any_of(links, [&](const Link& l) { return l.from == a->second && l.output == output; })) return true;
    links.push_back({a->second, output});
    s_->joined = true;
    return true;
}

bool AudioGraph::connectParam(int from, int output, int to, int param) {
    const std::lock_guard lock(s_->mu);
    const auto a = s_->held.find(from);
    Param* p = s_->param(to, param);
    if (a == s_->held.end() || !p || output < 0 || static_cast<size_t>(output) >= a->second->out.size()) return false;
    if (std::ranges::any_of(p->inputs, [&](const Link& l) { return l.from == a->second && l.output == output; })) return true;
    p->inputs.push_back({a->second, output});
    s_->joined = true;
    return true;
}

void AudioGraph::disconnect(int from, int output, int to, int input, int param) {
    std::vector<std::shared_ptr<Node>> keep;   // (gone after the lock is)
    const std::lock_guard lock(s_->mu);
    const auto cut = [&](std::vector<Link>& links) {
        std::erase_if(links, [&](const Link& l) {
            if (l.from->id != from || (output >= 0 && l.output != output)) return false;
            keep.push_back(l.from);
            s_->joined = true;
            return true;
        });
    };
    for (const auto& w : s_->all) {
        const auto n = w.lock();
        if (!n || (to >= 0 && n->id != to)) continue;
        if (param < 0)
            for (size_t i = 0; i < n->inputs.size(); ++i)
                if (input < 0 || i == static_cast<size_t>(input)) cut(n->inputs[i]);
        if (to < 0 || param >= 0)
            for (size_t i = 0; i < n->params.size(); ++i)
                if (param < 0 || i == static_cast<size_t>(param)) cut(n->params[i].inputs);
    }
}

void AudioGraph::setParam(int node, int param, float value) {
    const std::lock_guard lock(s_->mu);
    Param* p = s_->param(node, param);
    if (!p) return;
    if (!p->events.empty()) p->insert(Event{Change::Set, s_->now(), value, 0, {}}, s_->now());
    p->value = value;
}

void AudioGraph::change(int node, int param, Change how, double value, double at, double extra, std::vector<float> curve) {
    if (how == Change::Curve && curve.size() < 2) return;
    const std::lock_guard lock(s_->mu);
    if (Param* p = s_->param(node, param)) p->insert(Event{how, at, value, extra, std::move(curve)}, s_->now());
}

void AudioGraph::cancel(int node, int param, double at, bool hold) {
    const std::lock_guard lock(s_->mu);
    if (Param* p = s_->param(node, param)) p->cancel(at, s_->now(), hold);
}

float AudioGraph::param(int node, int param) const {
    const std::lock_guard lock(s_->mu);
    const Param* p = s_->param(node, param);
    return p ? std::clamp(p->value, p->spec.least, p->spec.most) : 0;
}

void AudioGraph::set(int node, const std::string& name, double v) {
    const std::lock_guard lock(s_->mu);
    Node* n = s_->find(node);
    if (!n || !std::isfinite(v)) return;
    const auto whole = [&](double lo, double hi) { return static_cast<int>(std::clamp(v, lo, hi)); };
    if (name == "channelCount") n->channel_count = whole(1, kMaxChannels);
    else if (name == "channelCountMode") n->channel_mode = whole(0, 2);
    else if (name == "discrete") n->discrete = v != 0;
    else if (name == "type") {
        n->type = whole(0, 7);
        if (n->kind == Kind::Oscillator) n->wave = n->type >= 1 && n->type <= 3 ? Wave::standard(n->type) : nullptr;
    }
    else if (name == "loop") n->loop = v != 0;
    else if (name == "loopStart") n->loop_start = std::max(0.0, v);
    else if (name == "loopEnd") n->loop_end = std::max(0.0, v);
    else if (name == "maxDelay") {
        n->max_delay = std::clamp(v, 0.0, 180.0);
        n->ring.assign(1, std::vector<float>(static_cast<size_t>(std::ceil(n->max_delay * rate_)) + 2 * kQ, 0));
        n->tail = n->ring[0].size() / kQ + 1;
    }
    else if (name == "distance") n->distance = whole(0, 2);
    else if (name == "refDistance") n->ref = std::max(0.0, v);
    else if (name == "maxDistance") n->farthest = std::max(1e-9, v);
    else if (name == "rolloff") n->rolloff = std::max(0.0, v);
    else if (name == "coneInner") n->cone_inner = v;
    else if (name == "coneOuter") n->cone_outer = v;
    else if (name == "coneGain") n->cone_gain = std::clamp(v, 0.0, 1.0);
    else if (name == "fftSize") n->fft_size = static_cast<size_t>(whole(32, 32768)), n->smoothed.clear();
    else if (name == "smoothing") n->smoothing = std::clamp(v, 0.0, 1.0);
    else if (name == "minDecibels") n->min_db = v;
    else if (name == "maxDecibels") n->max_db = v;
    else if (name == "bufferSize") n->block = static_cast<size_t>(whole(256, 16384));
    else if (name == "inputs") n->script_in = whole(0, kMaxChannels);
    else if (name == "outputs") n->script_out = whole(0, kMaxChannels);
}

void AudioGraph::setSamples(int node, std::shared_ptr<const SoundSamples> samples, bool normalize) {
    std::vector<Node::Pair> echoes;
    bool echo = false;
    {
        const std::lock_guard lock(s_->mu);
        const Node* n = s_->find(node);
        echo = n && n->kind == Kind::Convolver;
    }
    if (echo && samples && samples->frames() > 0) {   // (a long one takes a while: not while the sound waits)
        const float scale = normalize ? echoScale(*samples) : 1;
        const auto make = [&](size_t c) {
            std::vector<float> h = samples->channels[c];
            for (float& v : h) v *= scale;
            return std::make_unique<Echo>(h);
        };
        const size_t n = samples->channels.size();
        if (n == 4) for (int i = 0; i < 4; ++i) echoes.push_back({i / 2, i % 2, make(static_cast<size_t>(i))});
        else for (int i = 0; i < 2; ++i) echoes.push_back({i, i, make(n >= 2 ? static_cast<size_t>(i) : 0)});
    }
    const std::lock_guard lock(s_->mu);
    Node* n = s_->find(node);
    if (!n) return;
    n->samples = std::move(samples);
    if (echo) {
        std::swap(n->echoes, echoes);
        n->tail = n->samples ? n->samples->frames() / kQ + 16 : 0;
    }
}

void AudioGraph::setCurve(int node, std::vector<float> curve) {
    const std::lock_guard lock(s_->mu);
    if (Node* n = s_->find(node)) n->curve = std::move(curve);
}

void AudioGraph::setWave(int node, std::span<const float> real, std::span<const float> imag, bool normalize) {
    if (real.size() < 2 || real.size() != imag.size()) return;
    auto wave = std::make_shared<const Wave>(real, imag, normalize);
    const std::lock_guard lock(s_->mu);
    if (Node* n = s_->find(node)) n->wave = std::move(wave), n->type = 4;
}

void AudioGraph::setFilter(int node, std::vector<double> forward, std::vector<double> back) {
    if (forward.empty() || back.empty() || back[0] == 0) return;
    for (double& v : forward) v /= back[0];
    for (size_t i = back.size(); i-- > 0;) back[i] /= back[0];
    const size_t n = std::max(forward.size(), back.size());
    forward.resize(n, 0);
    back.resize(n, 0);
    const std::lock_guard lock(s_->mu);
    if (Node* f = s_->find(node)) {
        f->forward = std::move(forward);
        f->back = std::move(back);
        f->iir.assign(kMaxChannels, std::vector<double>(n, 0));
    }
}

void AudioGraph::start(int node, double when, double offset, double length) {
    const std::lock_guard lock(s_->mu);
    Node* n = s_->find(node);
    if (!n || !n->source() || n->started) return;
    n->started = true;
    n->start_at = std::max(when, s_->now());
    n->offset = std::max(0.0, offset);
    n->length = length;
}

void AudioGraph::stop(int node, double when) {
    const std::lock_guard lock(s_->mu);
    if (Node* n = s_->find(node); n && n->started) n->stop_at = std::max(when, s_->now());
}

float AudioGraph::reduction(int node) const {
    const std::lock_guard lock(s_->mu);
    const Node* n = s_->find(node);
    return n ? static_cast<float>(n->reduced) : 0;
}

void AudioGraph::response(int node, std::span<const float> hz, std::span<float> gain, std::span<float> phase) const {
    std::vector<double> b, a;
    {
        const std::lock_guard lock(s_->mu);
        const Node* n = s_->find(node);
        if (!n) return;
        if (n->kind == Kind::Biquad && n->params.size() >= 4) {
            const auto v = [&](size_t i) { return static_cast<double>(n->params[i].value); };
            const Coefficients c = biquad(n->type, v(0), v(1), v(2), v(3), rate_);
            b = {c.b0, c.b1, c.b2};
            a = {1, c.a1, c.a2};
        } else {
            b = n->forward;
            a = n->back;
        }
    }
    for (size_t i = 0; i < hz.size() && i < gain.size() && i < phase.size(); ++i) {
        if (!(hz[i] >= 0 && hz[i] <= rate_ / 2)) {
            gain[i] = phase[i] = std::numeric_limits<float>::quiet_NaN();
            continue;
        }
        const std::complex<double> z = std::polar(1.0, -2 * kPi * hz[i] / rate_);
        std::complex<double> up = 0, down = 0;
        for (size_t k = b.size(); k-- > 0;) up = up * z + b[k];
        for (size_t k = a.size(); k-- > 0;) down = down * z + a[k];
        const std::complex<double> h = up / down;
        gain[i] = static_cast<float>(std::abs(h));
        phase[i] = static_cast<float>(std::arg(h));
    }
}

void AudioGraph::look(int node, Look what, std::span<uint8_t> bytes, std::span<float> floats) {
    std::vector<float> heard;
    std::shared_ptr<Node> n;
    uint64_t at = 0;
    {
        const std::lock_guard lock(s_->mu);
        const auto it = s_->held.find(node);
        if (it == s_->held.end() || it->second->kind != Kind::Analyser) return;
        n = it->second;
        at = s_->quanta;
        const std::vector<float>& ring = n->ring[0];
        heard.resize(n->fft_size);
        for (size_t i = 0; i < heard.size(); ++i) heard[i] = ring[(n->ring_at + ring.size() - heard.size() + i) % ring.size()];
    }
    const auto toByte = [](double v) { return static_cast<uint8_t>(std::clamp(v, 0.0, 255.0)); };
    if (what == Look::FloatTime) return void(std::copy_n(heard.begin(), std::min(heard.size(), floats.size()), floats.begin()));
    if (what == Look::ByteTime) {
        for (size_t i = 0; i < heard.size() && i < bytes.size(); ++i) bytes[i] = toByte(128 * (1 + static_cast<double>(heard[i])));
        return;
    }
    // (Worked out once for a moment's sound, however often it's asked for: what's smoothed is
    // by the page's looks.) Only the page's thread touches these.
    const size_t half = n->fft_size / 2;
    if (n->smoothed.size() != half || n->looked_at != at + 1) {
        if (n->smoothed.size() != half) n->smoothed.assign(half, 0);
        n->looked_at = at + 1;
        std::vector<std::complex<float>> v(heard.size());
        for (size_t i = 0; i < heard.size(); ++i) {
            const double t = 2 * kPi * static_cast<double>(i) / static_cast<double>(heard.size());
            v[i] = heard[i] * static_cast<float>(0.42 - 0.5 * std::cos(t) + 0.08 * std::cos(2 * t));   // (Blackman's window)
        }
        Fft::of(heard.size()).run(v, false);
        for (size_t k = 0; k < half; ++k) {
            const auto s = static_cast<float>(n->smoothing) * n->smoothed[k] + static_cast<float>(1 - n->smoothing) * std::abs(v[k]) / static_cast<float>(heard.size());
            n->smoothed[k] = std::isfinite(s) ? s : 0;
        }
    }
    for (size_t k = 0; k < half; ++k) {
        const double db = 20 * std::log10(static_cast<double>(n->smoothed[k]));
        if (k < floats.size()) floats[k] = static_cast<float>(db);
        if (k < bytes.size()) bytes[k] = toByte(255 / (n->max_db - n->min_db) * (db - n->min_db));
    }
}

double AudioGraph::now() const {
    const std::lock_guard lock(s_->mu);
    return s_->now();
}

std::vector<int> AudioGraph::ended() {
    const std::lock_guard lock(s_->mu);
    return std::exchange(s_->ended, {});
}
std::vector<AudioGraph::Block> AudioGraph::blocks() {
    const std::lock_guard lock(s_->mu);
    return std::exchange(s_->blocks, {});
}
void AudioGraph::answer(int node, std::vector<std::vector<float>> output) {
    const std::lock_guard lock(s_->mu);
    if (Node* n = s_->find(node); n && n->made.size() < 8) n->made.push_back(std::move(output));
}

// ── A quantum ───────────────────────────────────────────────────────────────────────────

// A delay in a loop gives what it has before it's given anything; which those are.
void AudioGraph::State::findLoops() {
    joined = false;
    std::vector<std::shared_ptr<Node>> delays;
    for (const auto& w : all)
        if (auto n = w.lock(); n && n->kind == Kind::Delay) delays.push_back(std::move(n));
    for (const auto& d : delays) {
        std::unordered_map<const Node*, bool> seen;
        std::vector<const Node*> todo{d.get()};
        bool round = false;
        while (!todo.empty() && !round) {
            const Node* n = todo.back();
            todo.pop_back();
            const auto look = [&](const std::vector<Link>& links) {
                for (const Link& l : links) {
                    if (l.from == d) round = true;
                    if (seen.emplace(l.from.get(), true).second) todo.push_back(l.from.get());
                }
            };
            for (const auto& i : n->inputs) look(i);
            for (const Param& p : n->params) look(p.inputs);
        }
        d->in_loop = round;
    }
}

void AudioGraph::State::collect(std::vector<Link>& links, Bus& to, int mode, int count, bool discrete) {
    int most = 1;
    for (const Link& l : links) {
        work(*l.from);
        most = std::max(most, l.from->out[static_cast<size_t>(l.output)].channels());
    }
    to.clear(mode == 2 ? count : mode == 1 ? std::min(most, count) : most);
    for (const Link& l : links) mixInto(to, l.from->out[static_cast<size_t>(l.output)], discrete);
    std::erase_if(links, [&](const Link& l) { return gone(*l.from); });
}

void AudioGraph::State::work(Node& n) {
    if (n.done_at == quanta + 1) return;
    if (n.busy) {   // (a loop with no delay in it: nothing goes round)
        for (Bus& b : n.out) b.clear(1);
        return;
    }
    n.busy = true;
    std::vector<Bus> in(n.inputs.size());
    if (!n.in_loop)
        for (size_t i = 0; i < in.size(); ++i) collect(n.inputs[i], in[i], n.channel_mode, n.channel_count, n.discrete);
    for (Param& p : n.params) {
        p.compute(now(), 1 / rate);
        if (!p.inputs.empty()) {
            Bus sum;
            collect(p.inputs, sum, 2, 1, false);
            if (!sum.silent) {
                for (size_t i = 0; i < kQ; ++i) p.now[i] += sum.ch[0][i];
                p.steady = false;
            }
        }
        p.settle();
    }
    if (n.in_loop) {
        readDelay(n, true);
        n.busy = false;
        n.done_at = quanta + 1;
        later.push_back(n.shared_from_this());
        return;
    }
    process(n, in);
    const bool heard = std::ranges::any_of(n.out, [](const Bus& b) { return !b.silent; }) || std::ranges::any_of(in, [](const Bus& b) { return !b.silent; });
    n.quiet = heard ? 0 : n.quiet + 1;
    n.busy = false;
    n.done_at = quanta + 1;
}

std::pair<size_t, size_t> AudioGraph::State::playing(Node& n) {
    if (!n.started || n.finished) return {0, 0};
    const double from = static_cast<double>(quanta * kQ);
    const auto frame = [&](double t) { return std::clamp(std::ceil(t * rate - 1e-4) - from, 0.0, static_cast<double>(kQ)); };
    return {static_cast<size_t>(frame(n.start_at)), static_cast<size_t>(std::isfinite(n.stop_at) ? frame(n.stop_at) : static_cast<double>(kQ))};
}

void AudioGraph::State::playBuffer(Node& n) {
    Bus& out = n.out[0];
    const auto [first, last] = playing(n);
    const bool ends = n.started && last < kQ;
    if (!n.samples || n.samples->frames() == 0 || first >= last) {
        out.clear(1);
        if (ends || (n.started && first < kQ && n.samples && n.samples->frames() == 0)) finish(n);
        return;
    }
    const SoundSamples& s = *n.samples;
    const auto frames = static_cast<double>(s.frames());
    const double step = std::max(0.0, static_cast<double>(n.params[0].now[0]) * std::exp2(static_cast<double>(n.params[1].now[0]) / 1200)) * static_cast<double>(s.rate) / rate;
    out.clear(static_cast<int>(s.channels.size()));
    if (!n.going) {
        n.going = true;
        n.place = std::min(n.offset * static_cast<double>(s.rate), frames);
        const double late = (static_cast<double>(quanta * kQ + first) - n.start_at * rate) * step;   // (begun between two frames)
        if (late > 1e-3) n.place += late;
    }
    double lo = 0, hi = frames;
    if (n.loop && n.loop_end > n.loop_start && n.loop_start * static_cast<double>(s.rate) < frames) {
        lo = n.loop_start * static_cast<double>(s.rate);
        hi = std::min(frames, n.loop_end * static_cast<double>(s.rate));
    }
    const double most = n.length >= 0 ? n.length * static_cast<double>(s.rate) : std::numeric_limits<double>::infinity();
    out.silent = false;
    bool over = ends;
    const size_t channels = out.ch.size();
    for (size_t i = first; i < last; ++i) {
        if (n.played >= most - 1e-6) { over = true; break; }
        if (n.loop) {
            if (n.place >= hi) n.place = lo + std::fmod(n.place - lo, hi - lo);
        } else if (n.place >= frames - 1e-6) { over = true; break; }
        const double whole = std::floor(n.place);
        const auto k = static_cast<size_t>(whole);
        const auto part = static_cast<float>(n.place - whole);
        if (part < 1e-5f) {
            for (size_t c = 0; c < channels; ++c) out.ch[c][i] = s.channels[c][k];
        } else {
            size_t next = k + 1;
            if (n.loop && static_cast<double>(next) >= hi) next = static_cast<size_t>(lo);
            for (size_t c = 0; c < channels; ++c) {
                const float a = s.channels[c][k], b = next < s.frames() ? s.channels[c][next] : 0;
                out.ch[c][i] = a + (b - a) * part;
            }
        }
        n.place += step;
        n.played += step;
    }
    if (over) finish(n);
}

void AudioGraph::State::playWave(Node& n) {
    Bus& out = n.out[0];
    const auto [first, last] = playing(n);
    out.clear(1);
    if (first < last) {
        out.silent = false;
        const Param &hz = n.params[0], &detune = n.params[1];
        const bool steady = hz.steady && detune.steady;
        double step = 0;
        const std::vector<float>* table = nullptr;
        for (size_t i = first; i < last; ++i) {
            if (i == first || !steady) {
                const double f = static_cast<double>(hz.now[i]) * (detune.now[i] == 0 ? 1.0 : std::exp2(static_cast<double>(detune.now[i]) / 1200));
                step = std::abs(f) < rate / 2 ? f / rate : 0;
                table = !n.wave ? nullptr : std::abs(f) < rate / 2 ? &n.wave->below(rate / 2 / std::max(std::abs(f), 1e-3)) : nullptr;
                if (n.wave && !table) continue;   // (too high to be heard)
            }
            if (!n.wave) {
                out.ch[0][i] = static_cast<float>(std::sin(2 * kPi * n.phase));
            } else if (table) {
                const double at = n.phase * Wave::kSize;
                const auto k = std::min(static_cast<size_t>(at), Wave::kSize - 1);
                const auto part = static_cast<float>(at - static_cast<double>(k));
                out.ch[0][i] = (*table)[k] + ((*table)[k + 1] - (*table)[k]) * part;
            }
            n.phase += step;
            n.phase -= std::floor(n.phase);
        }
    }
    if (n.started && last < kQ) finish(n);
}

void AudioGraph::State::writeRing(Node& n, const Bus& in, size_t size) {
    // (As many channels as have come: one that was mono goes on as both of two.)
    while (n.ring.size() < in.ch.size()) n.ring.push_back(n.ring.empty() ? std::vector<float>(size, 0) : n.ring[0]);
    for (size_t c = 0; c < n.ring.size(); ++c) {
        const Quantum& from = in.ch[c < in.ch.size() ? c : 0];
        const bool has = c < in.ch.size() || in.ch.size() == 1;
        for (size_t i = 0; i < kQ; ++i) n.ring[c][(n.ring_at + i) % size] = has ? from[i] : 0;
    }
    n.ring_at = (n.ring_at + kQ) % size;
}

// A delay's output: `early`, before this quantum's input is in it.
void AudioGraph::State::readDelay(Node& n, bool early) {
    Bus& out = n.out[0];
    out.clear(static_cast<int>(std::max<size_t>(1, n.ring.size())));
    if (n.ring.empty() || n.ring[0].empty()) return;
    const size_t size = n.ring[0].size();
    const double base = static_cast<double>(early ? n.ring_at : n.ring_at + size - kQ) + static_cast<double>(size);
    for (size_t i = 0; i < kQ; ++i) {
        double late = std::clamp(static_cast<double>(n.params[0].now[i]), 0.0, n.max_delay) * rate;
        if (early) late = std::max(late, static_cast<double>(kQ));
        const double at = base + static_cast<double>(i) - late, whole = std::floor(at + 1e-6);
        const auto part = static_cast<float>(std::max(0.0, at - whole));
        const size_t k = static_cast<size_t>(whole) % size;
        for (size_t c = 0; c < out.ch.size(); ++c) {
            const float a = n.ring[c][k], v = part < 1e-5f ? a : a + (n.ring[c][(k + 1) % size] - a) * part;
            out.ch[c][i] = v;
            if (v != 0) out.silent = false;
        }
    }
}

void AudioGraph::State::compress(Node& n, const Bus& in) {
    Bus& out = n.out[0];
    out.clear(in.channels());
    if (in.silent && n.quiet > n.ahead[0].size() / kQ + 2) return void(n.reduced = 0);   // (all of it has gone through)
    const double threshold = static_cast<double>(n.params[0].now[0]), knee = static_cast<double>(n.params[1].now[0]), ratio = static_cast<double>(n.params[2].now[0]);
    const double attack = std::max(static_cast<double>(n.params[3].now[0]), 1e-4), release = std::max(static_cast<double>(n.params[4].now[0]), 1e-4);
    // How loud a sound that loud becomes, in dB.
    const auto shaped = [&](double x) {
        if (x <= threshold) return x;
        const double over = x - threshold, less = 1 / ratio - 1;
        return knee > 0 && over < knee ? x + less * over * over / (2 * knee) : x + less * (over - knee / 2);
    };
    const double makeup = std::pow(10, -shaped(0) * 0.6 / 20);
    const double fast = std::exp(-1 / (attack * rate)), slow = std::exp(-1 / (release * rate));
    const size_t size = n.ahead[0].size();
    for (size_t i = 0; i < kQ; ++i) {
        float peak = 0;
        for (const Quantum& c : in.ch) peak = std::max(peak, std::abs(c[i]));
        const double x = peak > 1e-6f ? 20 * std::log10(static_cast<double>(peak)) : -120, want = shaped(x) - x;
        const double k = want < n.reduced ? fast : slow;
        n.reduced = want + (n.reduced - want) * k;
        const auto g = static_cast<float>(std::pow(10, n.reduced / 20) * makeup);
        for (size_t c = 0; c < 2; ++c) {
            float& held = n.ahead[c][n.ahead_at];
            const float v = std::exchange(held, in.ch[std::min(c, in.ch.size() - 1)][i]) * g;
            if (c < out.ch.size()) out.ch[c][i] = v;
            if (v != 0) out.silent = false;
        }
        n.ahead_at = (n.ahead_at + 1) % size;
    }
    if (n.reduced > -1e-6) n.reduced = 0;
}

void AudioGraph::State::place(Node& n, const Bus& in) {
    work(*listener);
    const auto v = [](const Node& of, size_t i) { return Vec{static_cast<double>(of.params[i].now[0]), static_cast<double>(of.params[i + 1].now[0]), static_cast<double>(of.params[i + 2].now[0])}; };
    const Vec at = v(n, 0), facing = v(n, 3), me = v(*listener, 0), forward = v(*listener, 3), up = v(*listener, 6);
    const Vec to = at.minus(me);
    const double far = to.size();
    // Left or right: the angle in the plane of the ears, what's behind as if before.
    double pan = 0;
    const Vec right = forward.cross(up).unit();
    if (far > 0 && right.size() > 0) {
        const Vec ahead = forward.unit(), above = right.cross(ahead), dir = to.unit();
        const Vec flat = dir.minus(above, dir.dot(above)).unit();
        if (flat.size() > 0) {
            double angle = 180 / kPi * std::acos(std::clamp(flat.dot(right), -1.0, 1.0));
            angle = flat.dot(ahead) < 0 ? 360 - angle : angle;
            angle = angle <= 270 ? 90 - angle : 450 - angle;
            if (angle < -90) angle = -180 - angle;
            else if (angle > 90) angle = 180 - angle;
            pan = angle / 90;
        }
    }
    double gain = 1;
    if (n.distance == 0) {
        const double lo = std::min(n.ref, n.farthest), hi = std::max(n.ref, n.farthest);
        gain = lo == hi ? 1 - std::min(n.rolloff, 1.0) : 1 - std::min(n.rolloff, 1.0) * (std::clamp(far, lo, hi) - lo) / (hi - lo);
    } else if (n.ref <= 0) {
        gain = 0;
    } else {
        const double d = std::max(far, n.ref);
        gain = n.distance == 1 ? n.ref / (n.ref + n.rolloff * (d - n.ref)) : std::pow(d / n.ref, -n.rolloff);
    }
    if (facing.size() > 0 && far > 0 && (n.cone_inner < 360 || n.cone_outer < 360)) {
        const double angle = 180 / kPi * std::acos(std::clamp(-to.unit().dot(facing.unit()), -1.0, 1.0));
        const double inner = std::abs(n.cone_inner) / 2, outer = std::abs(n.cone_outer) / 2;
        if (angle > inner) gain *= angle >= outer ? n.cone_gain : 1 + (n.cone_gain - 1) * (angle - inner) / (outer - inner);
    }
    // (Moved, it glides there: a jump would click.)
    if (n.last_gain < 0) n.last_pan = pan, n.last_gain = gain;
    const auto glide = [](double from, double to_, size_t i) { return from + (to_ - from) * static_cast<double>(i + 1) / static_cast<double>(kQ); };
    panned(in, n.out[0], [&](size_t i) { return n.last_pan == pan ? pan : glide(n.last_pan, pan, i); }, [&](size_t i) { return n.last_gain == gain ? gain : glide(n.last_gain, gain, i); });
    n.last_pan = pan;
    n.last_gain = gain;
}

void AudioGraph::State::script(Node& n, const Bus& in) {
    Bus& out = n.out[0];
    out.clear(std::max(1, n.script_out));
    if (n.block == 0) return;
    if (n.collecting.empty()) n.collecting.resize(static_cast<size_t>(std::max(1, n.script_in)));
    for (size_t c = 0; c < n.collecting.size(); ++c) {
        const Quantum* from = c < in.ch.size() ? &in.ch[c] : in.ch.size() == 1 ? in.ch.data() : nullptr;
        if (from) n.collecting[c].insert(n.collecting[c].end(), from->begin(), from->end());
        else n.collecting[c].resize(n.collecting[c].size() + kQ, 0);
    }
    if (n.collecting[0].size() >= n.block) {
        if (blocks.size() < 64) {
            if (n.script_in == 0) n.collecting.clear();
            blocks.push_back({n.id, now() + static_cast<double>(kQ + n.block) / rate, std::move(n.collecting)});
            said = true;
        }
        n.collecting.clear();
    }
    if (n.made.empty()) return;
    const auto& now_playing = n.made.front();
    out.silent = false;
    size_t size = 0;
    for (size_t c = 0; c < now_playing.size(); ++c) {
        size = std::max(size, now_playing[c].size());
        for (size_t i = 0; i < kQ && c < out.ch.size() && n.made_at + i < now_playing[c].size(); ++i) out.ch[c][i] = now_playing[c][n.made_at + i];
    }
    n.made_at += kQ;
    if (n.made_at >= size) n.made.pop_front(), n.made_at = 0;
}

void AudioGraph::State::process(Node& n, std::vector<Bus>& in) {
    Bus& out = n.out[0];
    switch (n.kind) {
        case Kind::Destination:
        case Kind::Listener:
            out = std::move(in[0]);
            break;
        case Kind::Silence:
            out.clear(1);
            break;
        case Kind::Gain:
            out = std::move(in[0]);
            if (!out.silent)
                for (Quantum& c : out.ch)
                    for (size_t i = 0; i < kQ; ++i) c[i] *= n.params[0].now[i];
            break;
        case Kind::Buffer: playBuffer(n); break;
        case Kind::Oscillator: playWave(n); break;
        case Kind::Constant: {
            const auto [first, last] = playing(n);
            out.clear(1);
            if (first < last) {
                out.silent = false;
                for (size_t i = first; i < last; ++i) out.ch[0][i] = n.params[0].now[i];
            }
            if (n.started && last < kQ) finish(n);
            break;
        }
        case Kind::StereoPan:
            panned(in[0], out, [&](size_t i) { return n.params[0].now[i]; }, [](size_t) { return 1.0f; });
            break;
        case Kind::Panner: place(n, in[0]); break;
        case Kind::Biquad: {
            // (It rings on after its input: as many channels as had been.)
            const int channels = in[0].silent && !out.silent ? out.channels() : in[0].channels();
            const bool rests = in[0].silent && std::ranges::all_of(n.memory, [](const Node::Memory& m) { return m.y1 == 0 && m.y2 == 0 && m.x1 == 0 && m.x2 == 0; });
            out.clear(channels);
            if (rests) break;
            out.silent = false;
            const bool steady = std::ranges::all_of(n.params, [](const Param& p) { return p.steady; });
            Coefficients k;
            const auto at = [&](size_t i) {
                const auto v = [&](size_t p) { return static_cast<double>(n.params[p].now[i]); };
                return biquad(n.type, v(0), v(1), v(2), v(3), rate);
            };
            k = at(0);
            for (size_t i = 0; i < kQ; ++i) {
                if (!steady && i > 0) k = at(i);
                for (size_t c = 0; c < out.ch.size(); ++c) {
                    Node::Memory& m = n.memory[c];
                    const double x = c < in[0].ch.size() ? static_cast<double>(in[0].ch[c][i]) : 0;
                    const double y = k.b0 * x + k.b1 * m.x1 + k.b2 * m.x2 - k.a1 * m.y1 - k.a2 * m.y2;
                    m = {x, m.x1, y, m.y1};
                    out.ch[c][i] = static_cast<float>(y);
                }
            }
            for (Node::Memory& m : n.memory)   // (what's next to nothing is nothing, and one gone wild starts afresh)
                if ((std::abs(m.y1) < 1e-10 && std::abs(m.y2) < 1e-10) || !std::isfinite(m.y1)) m.y1 = m.y2 = 0;
            break;
        }
        case Kind::Iir: {
            const int channels = in[0].silent && !out.silent ? out.channels() : in[0].channels();
            out.clear(channels);
            if (n.iir.empty()) break;
            const size_t order = n.forward.size();
            for (size_t c = 0; c < out.ch.size(); ++c) {
                std::vector<double>& z = n.iir[c];
                for (size_t i = 0; i < kQ; ++i) {
                    const double x = c < in[0].ch.size() ? static_cast<double>(in[0].ch[c][i]) : 0;
                    const double y = n.forward[0] * x + z[0];
                    for (size_t j = 1; j < order; ++j) z[j - 1] = n.forward[j] * x - n.back[j] * y + (j + 1 < order ? z[j] : 0);
                    out.ch[c][i] = static_cast<float>(y);
                    if (std::abs(y) > 1e-10) out.silent = false;
                }
                for (double& s : z) if (std::abs(s) < 1e-15 || !std::isfinite(s)) s = 0;
            }
            break;
        }
        case Kind::Delay:
            if (n.ring.empty()) { out = std::move(in[0]); break; }
            writeRing(n, in[0], n.ring[0].size());
            readDelay(n, false);
            break;
        case Kind::Convolver: {
            if (n.echoes.empty()) { out.clear(1); break; }
            out.clear(2);
            if (in[0].silent && n.quiet > n.tail) break;
            for (Node::Pair& p : n.echoes) p.echo->run(in[0].ch[std::min(static_cast<size_t>(p.in), in[0].ch.size() - 1)].data(), out.ch[static_cast<size_t>(p.out)].data());
            // (The echo of a sound that has ended: till it's died away.)
            out.silent = in[0].silent && std::ranges::all_of(out.ch, [](const Quantum& c) { return std::ranges::all_of(c, [](float v) { return std::abs(v) < 1e-7f; }); });
            break;
        }
        case Kind::Analyser: {
            Bus mono;
            mono.clear(1);
            mixInto(mono, in[0], false);
            std::vector<float>& ring = n.ring[0];
            for (size_t i = 0; i < kQ; ++i) ring[(n.ring_at + i) % ring.size()] = mono.ch[0][i];
            n.ring_at = (n.ring_at + kQ) % ring.size();
            out = std::move(in[0]);
            break;
        }
        case Kind::Compressor: compress(n, in[0]); break;
        case Kind::Shaper:
            out = std::move(in[0]);
            if (!n.curve.empty()) {   // (a curve may make something of silence)
                const float half = static_cast<float>(n.curve.size() - 1) / 2;
                bool heard = !out.silent;
                for (Quantum& c : out.ch)
                    for (float& v : c) {
                        const float at = std::clamp((v + 1) * half, 0.0f, 2 * half);
                        const auto k = std::min(static_cast<size_t>(at), n.curve.size() - 1);
                        const float a = n.curve[k], b = n.curve[std::min(k + 1, n.curve.size() - 1)];
                        v = a + (b - a) * (at - static_cast<float>(k));
                        heard = heard || v != 0;
                    }
                out.silent = !heard;
            }
            break;
        case Kind::Splitter:
            for (size_t o = 0; o < n.out.size(); ++o) {
                n.out[o].clear(1);
                if (o < in[0].ch.size() && !in[0].silent) n.out[o].ch[0] = in[0].ch[o], n.out[o].silent = false;
            }
            break;
        case Kind::Merger:
            out.clear(static_cast<int>(n.inputs.size()));
            for (size_t i = 0; i < in.size() && i < out.ch.size(); ++i)
                if (!in[i].silent) out.ch[i] = in[i].ch[0], out.silent = false;
            break;
        case Kind::Script: script(n, in[0]); break;
    }
}

void AudioGraph::quantum() {
    State& s = *s_;
    if (s.joined) s.findLoops();
    s.work(*s.destination);
    // What nobody hears still plays on, and ends; and an analyser listens with nothing after it.
    for (size_t i = 0; i < s.alone.size(); ++i)
        if (const auto n = s.alone[i].lock(); n && (n->kind == Kind::Analyser || n->started)) s.work(*n);
    std::erase_if(s.alone, [](const auto& w) { const auto n = w.lock(); return !n || n->finished; });
    // Now what's gone round, to be heard later. (Those found on the way too.)
    for (size_t i = 0; i < s.later.size(); ++i) {
        const auto d = s.later[i];
        Bus in;
        s.collect(d->inputs[0], in, d->channel_mode, d->channel_count, d->discrete);
        if (!d->ring.empty()) s.writeRing(*d, in, d->ring[0].size());
        d->quiet = in.silent && d->out[0].silent ? d->quiet + 1 : 0;
    }
    s.later.clear();
    ++s.quanta;
    if (s.quanta % 1024 == 0) std::erase_if(s.all, [](const auto& w) { return w.expired(); });
}

void AudioGraph::render(std::vector<std::vector<float>>& out, size_t frames) {
    bool said = false;
    {
        const std::lock_guard lock(s_->mu);
        out.resize(static_cast<size_t>(s_->destination->channel_count));
        for (size_t left = frames; left > 0;) {
            quantum();
            const size_t n = std::min(left, kQ);
            const Bus& b = s_->destination->out[0];
            for (size_t c = 0; c < out.size(); ++c) out[c].insert(out[c].end(), b.ch[std::min(c, b.ch.size() - 1)].begin(), b.ch[std::min(c, b.ch.size() - 1)].begin() + static_cast<ptrdiff_t>(n));
            left -= n;
        }
        said = std::exchange(s_->said, false);
    }
    if (said && notice) notice();
}

void AudioGraph::fill(int16_t* stereo, size_t frames, int out_rate) {
    bool said = false;
    {
        const std::lock_guard lock(s_->mu);
        State& s = *s_;
        const double step = rate_ / out_rate;
        const auto more = [&] {
            quantum();
            Bus two;
            two.clear(2);
            mixInto(two, s.destination->out[0], false);
            s.left.insert(s.left.end(), two.ch[0].begin(), two.ch[0].end());
            s.right.insert(s.right.end(), two.ch[1].begin(), two.ch[1].end());
        };
        const auto whole = [](float v) { return static_cast<int16_t>(std::lrint(std::clamp(std::isfinite(v) ? v : 0.0f, -1.0f, 1.0f) * 32767)); };
        for (size_t i = 0; i < frames; ++i, s.left_at += step) {
            const double at = std::floor(s.left_at);
            const auto k = static_cast<size_t>(at);
            while (s.left.size() < k + 4) more();
            const auto part = static_cast<float>(s.left_at - at);
            // (At another rate: a curve through the four around.)
            const auto read = [&](const std::vector<float>& v) {
                if (step == 1) return v[k];
                const float a = v[k], b = v[k + 1], c = v[k + 2], d = v[k + 3];
                return b + 0.5f * part * (c - a + part * (2 * a - 5 * b + 4 * c - d + part * (3 * (b - c) + d - a)));
            };
            stereo[2 * i] = whole(read(s.left));
            stereo[2 * i + 1] = whole(read(s.right));
        }
        const size_t gone = std::min(static_cast<size_t>(s.left_at), s.left.size());
        s.left.erase(s.left.begin(), s.left.begin() + static_cast<ptrdiff_t>(gone));
        s.right.erase(s.right.begin(), s.right.begin() + static_cast<ptrdiff_t>(gone));
        s.left_at -= static_cast<double>(gone);
        said = std::exchange(s.said, false);
    }
    if (said && notice) notice();
}

}  // namespace fbx::xweb
