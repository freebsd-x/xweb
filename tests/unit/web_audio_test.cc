// The sound pages make (web_audio.h), rendered to memory and looked at.

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <numbers>

#include "xweb/web_audio.h"

using namespace fbx::xweb;
using Kind = AudioGraph::Kind;
using Change = AudioGraph::Change;

namespace {

constexpr double kRate = 44100;
using Sound = std::vector<std::vector<float>>;

Sound render(AudioGraph& g, size_t frames) {
    Sound out;
    g.render(out, frames);
    return out;
}
std::shared_ptr<const SoundSamples> samples(std::vector<std::vector<float>> channels, float rate = 44100) {
    auto s = std::make_shared<SoundSamples>();
    s->rate = rate;
    s->channels = std::move(channels);
    return s;
}
int gain(AudioGraph& g, float v) { return g.add(Kind::Gain, {{v}}); }
int constant(AudioGraph& g, float v) { return g.add(Kind::Constant, {{v}}); }
int source(AudioGraph& g, std::shared_ptr<const SoundSamples> s) {
    const int n = g.add(Kind::Buffer, {{1}, {0}});
    g.setSamples(n, std::move(s), false);
    return n;
}
// How much of a note is in it.
double noteIn(const std::vector<float>& v, double hz, size_t from, size_t n) {
    double re = 0, im = 0;
    for (size_t i = 0; i < n; ++i) {
        const double t = 2 * std::numbers::pi * hz * static_cast<double>(i) / kRate;
        re += static_cast<double>(v[from + i]) * std::cos(t);
        im += static_cast<double>(v[from + i]) * std::sin(t);
    }
    return 2 * std::hypot(re, im) / static_cast<double>(n);
}

TEST(WebAudio, SamplesPlayExactly) {
    AudioGraph g(kRate, 1);
    const int a = source(g, samples({{1, 2, 3, 4}})), v = gain(g, 0.5f);
    g.connect(a, 0, v, 0);
    g.connect(v, 0, 0, 0);
    g.start(a, 200 / kRate);
    const Sound out = render(g, 300);
    ASSERT_EQ(1u, out.size());
    ASSERT_EQ(300u, out[0].size());
    for (size_t i = 0; i < 300; ++i) EXPECT_FLOAT_EQ(i >= 200 && i < 204 ? static_cast<float>(i - 199) / 2 : 0, out[0][i]) << i;
    EXPECT_EQ(std::vector<int>{a}, g.ended());
    EXPECT_TRUE(g.ended().empty());
}

TEST(WebAudio, SamplesLoopStretchAndStop) {
    // Loops 1..3 of 0..4, from 0; stops at frame 10.
    AudioGraph g(kRate, 1);
    const int a = source(g, samples({{10, 11, 12, 13, 14}}));
    g.connect(a, 0, 0, 0);
    g.set(a, "loop", 1);
    g.set(a, "loopStart", 1 / kRate);
    g.set(a, "loopEnd", 3 / kRate);
    g.start(a, 0);
    g.stop(a, 10 / kRate);
    const Sound out = render(g, 128);
    for (size_t i = 0; i < 10; ++i) EXPECT_FLOAT_EQ(i == 0 ? 10 : i % 2 ? 11 : 12, out[0][i]) << i;
    EXPECT_FLOAT_EQ(0, out[0][10]);
    // Half as fast, from an offset, for a while; and a file of half the rate is as long as it says.
    AudioGraph h(kRate, 1);
    const int b = source(h, samples({{0, 10, 20, 30, 40, 50}})), c = source(h, samples({{100, 200, 300}}, 22050));
    h.setParam(b, 0, 0.5f);
    h.connect(b, 0, 0, 0);
    h.start(b, 0, 1 / kRate, 2 / kRate);
    h.connect(c, 0, 0, 0);
    h.start(c, 64 / kRate);
    const Sound slow = render(h, 128);
    for (size_t i = 0; i < 6; ++i) EXPECT_NEAR(i < 4 ? 10 + 5.0 * static_cast<double>(i) : 0, slow[0][i], 1e-3) << i;
    for (size_t i = 0; i < 5; ++i) EXPECT_NEAR(100 + 50.0 * static_cast<double>(i), slow[0][64 + i], 1e-3) << i;
    EXPECT_FLOAT_EQ(0, slow[0][70]);
}

TEST(WebAudio, ParametersFollowTheirPlan) {
    AudioGraph g(kRate, 1);
    const int a = constant(g, 0);
    g.connect(a, 0, 0, 0);
    g.start(a, 0);
    const auto at = [](size_t frame) { return static_cast<double>(frame) / kRate; };
    g.change(a, 0, Change::Set, 1, at(100), 0);
    g.change(a, 0, Change::Linear, 3, at(300), 0);
    g.change(a, 0, Change::Exponential, 12, at(500), 0);
    g.change(a, 0, Change::Target, 0, at(600), at(50));
    g.change(a, 0, Change::Set, 5, at(1000), 0);
    g.change(a, 0, Change::Curve, 0, at(1100), at(100), {5, 7, 3});
    const Sound out = render(g, 1300);
    const auto near = [&](double want, size_t i) { EXPECT_NEAR(want, static_cast<double>(out[0][i]), 1e-3) << i; };
    near(0, 99);
    near(1, 100);
    near(2, 200);
    near(3, 300);
    near(6, 400);                       // (halfway from 3 to 12, by ratio)
    near(12, 550);
    near(12 * std::exp(-1), 650);
    near(12 * std::exp(-4), 800);
    near(5, 1050);
    near(6, 1125);
    near(7, 1150);
    near(3, 1250);
    EXPECT_FLOAT_EQ(3, g.param(a, 0));
}

TEST(WebAudio, ParametersCancelledAndHeld) {
    AudioGraph g(kRate, 1);
    const int a = constant(g, 1);
    g.connect(a, 0, 0, 0);
    g.start(a, 0);
    const auto at = [](size_t frame) { return static_cast<double>(frame) / kRate; };
    g.change(a, 0, Change::Linear, 5, at(400), 0);           // (from now's value)
    g.change(a, 0, Change::Set, 9, at(500), 0);
    g.cancel(a, 0, at(200), true);                           // held as it is there
    g.change(a, 0, Change::Set, 7, at(600), 0);
    g.cancel(a, 0, at(600), false);
    const Sound out = render(g, 700);
    EXPECT_NEAR(2, out[0][100], 1e-3);
    EXPECT_NEAR(3, out[0][200], 1e-3);
    EXPECT_NEAR(3, out[0][450], 1e-3);
    EXPECT_NEAR(3, out[0][650], 1e-3);
    // Set while there's a plan: from now.
    g.change(a, 0, Change::Set, 1, g.now() + 1, 0);
    g.setParam(a, 0, 4);
    EXPECT_FLOAT_EQ(4, render(g, 128)[0][5]);
}

TEST(WebAudio, NotesAndTheirOvertones) {
    // A square's: 4/π of its height the note itself, a third of that the third.
    AudioGraph g(kRate, 1);
    const int a = g.add(Kind::Oscillator, {{440}, {0}});
    g.connect(a, 0, 0, 0);
    g.start(a, 0);
    const Sound sine = render(g, 44100);
    EXPECT_NEAR(1, noteIn(sine[0], 440, 0, 44100), 1e-3);
    EXPECT_FLOAT_EQ(0, sine[0][0]);
    EXPECT_GT(sine[0][10], 0);
    g.set(a, "type", 1);
    g.setParam(a, 0, 1000);
    const Sound square = render(g, 44100);
    const double one = noteIn(square[0], 1000, 0, 44100);
    EXPECT_NEAR(one / 3, noteIn(square[0], 3000, 0, 44100), 0.01);
    EXPECT_NEAR(0, noteIn(square[0], 2000, 0, 44100), 0.01);
    // (Nothing where overtones past half the rate would come back as other notes: 44100 - 41000.)
    EXPECT_NEAR(0, noteIn(square[0], 3100, 0, 44100), 0.005);
    // An octave up by detuning; and one of another's making.
    g.set(a, "type", 0);
    g.setParam(a, 1, 1200);
    EXPECT_NEAR(1, noteIn(render(g, 44100)[0], 2000, 0, 44100), 1e-3);
    const std::vector<float> re{0, 0, 0}, im{0, 0, 1};
    g.setParam(a, 1, 0);
    g.setWave(a, re, im, true);
    EXPECT_NEAR(1, noteIn(render(g, 44100)[0], 2000, 0, 44100), 1e-2);
}

TEST(WebAudio, SpeakersMixedAndPlaced) {
    AudioGraph g(kRate, 2);
    const int l = source(g, samples({std::vector<float>(1000, 1), std::vector<float>(1000, 0)}));
    g.connect(l, 0, 0, 0);
    g.start(l, 0);
    Sound out = render(g, 128);
    EXPECT_FLOAT_EQ(1, out[0][5]);
    EXPECT_FLOAT_EQ(0, out[1][5]);
    // Mono to both; two to one is half of each; hard right; split and merged the other way round.
    AudioGraph h(kRate, 2);
    const int c = constant(h, 1);
    h.start(c, 0);
    h.connect(c, 0, 0, 0);
    out = render(h, 128);
    EXPECT_FLOAT_EQ(1, out[0][5]);
    EXPECT_FLOAT_EQ(1, out[1][5]);
    h.disconnect(c, -1, -1, -1, -1);
    const int pan = h.add(Kind::StereoPan, {{1, -1, 1}}), split = h.add(Kind::Splitter, {}, 2), merge = h.add(Kind::Merger, {}, 2);
    h.connect(c, 0, pan, 0);
    h.connect(pan, 0, 0, 0);
    out = render(h, 128);
    EXPECT_NEAR(0, out[0][5], 1e-6);
    EXPECT_NEAR(1, out[1][5], 1e-6);
    h.disconnect(pan, 0, 0, 0, -1);
    h.connect(pan, 0, split, 0);
    h.connect(split, 0, merge, 1);
    h.connect(split, 1, merge, 0);
    h.connect(merge, 0, 0, 0);
    out = render(h, 128);
    EXPECT_NEAR(1, out[0][5], 1e-6);
    EXPECT_NEAR(0, out[1][5], 1e-6);
    // In the room: to the left of who's listening, twice as far as it's as loud as it is.
    AudioGraph r(kRate, 2);
    const int s = constant(r, 1), p = r.add(Kind::Panner, {{-2}, {0}, {0}, {1}, {0}, {0}});
    r.start(s, 0);
    r.connect(s, 0, p, 0);
    r.connect(p, 0, 0, 0);
    out = render(r, 128);
    EXPECT_NEAR(0.5, out[0][100], 1e-6);
    EXPECT_NEAR(0, out[1][100], 1e-6);
    r.setParam(p, 0, 0);
    r.setParam(p, 2, 1);   // (behind: in the middle)
    out = render(r, 256);
    EXPECT_NEAR(std::numbers::sqrt2 / 2, out[0][200], 1e-6);
    EXPECT_NEAR(std::numbers::sqrt2 / 2, out[1][200], 1e-6);
}

TEST(WebAudio, FiltersLetThroughWhatTheySay) {
    AudioGraph g(kRate, 1);
    const int low = g.add(Kind::Oscillator, {{200}, {0}}), high = g.add(Kind::Oscillator, {{8000}, {0}});
    const int f = g.add(Kind::Biquad, {{1000}, {0}, {1}, {0}});
    for (const int n : {low, high}) g.connect(n, 0, f, 0), g.start(n, 0);
    g.connect(f, 0, 0, 0);
    const std::vector<float> hz{200, 8000, 30000};
    std::vector<float> much(3), phase(3);
    g.response(f, hz, much, phase);
    EXPECT_TRUE(std::isnan(much[2]));
    const Sound out = render(g, 88200);
    EXPECT_NEAR(much[0], noteIn(out[0], 200, 44100, 44100), 1e-3);
    EXPECT_NEAR(much[1], noteIn(out[0], 8000, 44100, 44100), 1e-3);
    EXPECT_GT(much[0], 0.95);
    EXPECT_LT(much[1], 0.02);
    // One of the page's own numbers: the mean of two neighbours lets nothing of half the rate through.
    const int own = g.add(Kind::Iir, {});
    g.setFilter(own, {1, 1}, {2});
    const std::vector<float> ends{0, 22050};
    std::vector<float> m2(2), p2(2);
    g.response(own, ends, m2, p2);
    EXPECT_NEAR(1, m2[0], 1e-6);
    EXPECT_NEAR(0, m2[1], 1e-6);
}

TEST(WebAudio, DelaysAndTheirLoops) {
    for (const bool gain_first : {false, true}) {
        SCOPED_TRACE(gain_first);
        // An echo, each half as loud: click → delay (1000 frames) → half → back into the delay.
        AudioGraph g(kRate, 1);
        const int click = source(g, samples({{1}})), d = g.add(Kind::Delay, {{static_cast<float>(1000 / kRate), 0, 1}}), half = gain(g, 0.5f);
        g.set(d, "maxDelay", 1);
        g.connect(click, 0, gain_first ? half : d, 0);
        g.connect(d, 0, half, 0);
        g.connect(half, 0, d, 0);
        g.connect(gain_first ? half : d, 0, 0, 0);
        g.start(click, 0);
        const Sound out = render(g, 4000);
        const float first = gain_first ? 0.5f : 0;
        EXPECT_NEAR(first, out[0][0], 1e-3);
        for (size_t k = 1; k <= 3; ++k) EXPECT_NEAR(std::pow(0.5, static_cast<double>(k - (gain_first ? 0 : 1)) + (gain_first ? 1 : 0)), out[0][k * 1000], 1e-3) << k;
        EXPECT_NEAR(0, out[0][1500], 1e-6);
    }
    // Without a loop, as short as it's told: 3 frames.
    AudioGraph g(kRate, 1);
    const int click = source(g, samples({{1}})), d = g.add(Kind::Delay, {{static_cast<float>(3 / kRate), 0, 1}});
    g.set(d, "maxDelay", 1);
    g.connect(click, 0, d, 0);
    g.connect(d, 0, 0, 0);
    g.start(click, 0);
    EXPECT_NEAR(1, render(g, 128)[0][3], 1e-3);
}

TEST(WebAudio, EchoesOfARoom) {
    // Against the sum it stands for, over both of its blocks' sizes.
    std::vector<float> h(3000), x(500);
    unsigned seed = 7;
    const auto some = [&] { return static_cast<float>((seed = seed * 1103515245u + 12345u) >> 16 & 1023) / 512 - 1; };
    for (float& v : h) v = some();
    for (float& v : x) v = some();
    AudioGraph g(kRate, 1);
    const int a = source(g, samples({x})), c = g.add(Kind::Convolver, {});
    g.setSamples(c, samples({h}), false);
    g.connect(a, 0, c, 0);
    g.connect(c, 0, 0, 0);
    g.start(a, 0);
    const Sound out = render(g, 4096);
    for (const size_t i : {0u, 1u, 127u, 500u, 1023u, 1024u, 1025u, 2047u, 2500u, 3498u, 3600u}) {
        double want = 0;
        for (size_t k = 0; k < x.size() && k <= i; ++k)
            if (i - k < h.size()) want += static_cast<double>(x[k]) * static_cast<double>(h[i - k]);
        EXPECT_NEAR(want, out[0][i], 2e-3) << i;
    }
}

TEST(WebAudio, AnalyserSeesTheNote) {
    AudioGraph g(kRate, 1);
    const int a = g.add(Kind::Oscillator, {{static_cast<float>(kRate / 2048 * 100)}, {0}}), an = g.add(Kind::Analyser, {});
    g.connect(a, 0, an, 0);   // (with nothing after it, it listens all the same)
    g.start(a, 0);
    g.set(an, "smoothing", 0);
    (void)render(g, 4096);
    std::vector<float> db(1024), wave(2048);
    std::vector<uint8_t> bytes(1024);
    g.look(an, AudioGraph::Look::FloatFrequency, {}, db);
    EXPECT_EQ(100, std::ranges::max_element(db) - db.begin());
    EXPECT_NEAR(20 * std::log10(0.42 / 2 * 2 / 2), db[100], 0.1);
    EXPECT_LT(db[300], -90);
    g.look(an, AudioGraph::Look::ByteFrequency, bytes, {});
    EXPECT_EQ(255, bytes[100]);
    EXPECT_EQ(0, bytes[300]);
    g.look(an, AudioGraph::Look::FloatTime, {}, wave);
    EXPECT_NEAR(1, *std::ranges::max_element(wave), 1e-2);
}

TEST(WebAudio, LoudOnesHeldBackShapesDrawn) {
    AudioGraph g(kRate, 1);
    const int a = constant(g, 1), c = g.add(Kind::Compressor, {{-24, -100, 0}, {30, 0, 40}, {12, 1, 20}, {0.003f, 0, 1}, {0.25f, 0, 1}});
    g.connect(a, 0, c, 0);
    g.connect(c, 0, 0, 0);
    g.start(a, 0);
    const Sound out = render(g, 44100);
    EXPECT_FLOAT_EQ(0, out[0][100]);                      // (6 ms late, to see what's coming)
    EXPECT_LT(g.reduction(c), -5);
    EXPECT_GT(out[0][44000], 0.2);
    EXPECT_LT(out[0][44000], 1);
    AudioGraph s(kRate, 1);
    const int b = constant(s, 0.5f), w = s.add(Kind::Shaper, {});
    s.setCurve(w, {-1, 0, 4});
    s.connect(b, 0, w, 0);
    s.connect(w, 0, 0, 0);
    s.start(b, 0);
    EXPECT_FLOAT_EQ(2, render(s, 128)[0][3]);
}

TEST(WebAudio, WhatsDoneWithGoes) {
    AudioGraph g(kRate, 1);
    const size_t before = g.size();
    for (int i = 0; i < 500; ++i) {   // (a game's shots, each with a volume of its own)
        const int a = source(g, samples({{1, 1, 1}})), v = gain(g, 0.1f);
        g.connect(a, 0, v, 0);
        g.connect(v, 0, 0, 0);
        g.start(a, i * 0.001);
        g.letGo(v);
        if (i % 50 == 49) (void)render(g, 2205);
    }
    (void)render(g, 1280);
    EXPECT_EQ(500u, g.ended().size());
    EXPECT_EQ(before + 500, g.size());   // (the sources, which the page still has)
    // Let go of while it's heard, it's heard to its end.
    const int a = source(g, samples({std::vector<float>(300, 1)})), v = gain(g, 1);
    g.connect(a, 0, v, 0);
    g.connect(v, 0, 0, 0);
    g.start(a, 0);
    g.letGo(v);
    g.letGo(a);
    EXPECT_FLOAT_EQ(1, render(g, 256)[0][200]);
}

TEST(WebAudio, ToSpeakersAtAnotherRate) {
    AudioGraph g(48000, 2);
    const int a = g.add(Kind::Oscillator, {{440}, {0}}), v = gain(g, 0.5f);
    g.connect(a, 0, v, 0);
    g.connect(v, 0, 0, 0);
    g.start(a, 0);
    std::vector<int16_t> pcm(2 * 44100);
    for (size_t at = 0; at < 44100; at += 1470) g.fill(pcm.data() + 2 * at, 1470, 44100);
    std::vector<float> left(44100);
    for (size_t i = 0; i < left.size(); ++i) {
        left[i] = pcm[2 * i] / 32767.0f;
        EXPECT_EQ(pcm[2 * i], pcm[2 * i + 1]);
    }
    EXPECT_NEAR(0.5, noteIn(left, 440, 0, 44100), 1e-3);
    EXPECT_NEAR(1, g.now(), 0.01);
}

}  // namespace
