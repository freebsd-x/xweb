#pragma once

// Web Audio's sound: a graph of nodes, 128 frames at a time, whatever becomes of them (the
// speakers, by Host::audio_out, or memory: an OfflineAudioContext). What pages see of it is
// made in JavaScript over this (script_audio.h).
//
// Every call may come from any thread: the page's changes the graph while the sound's reads it.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace fbx::xweb {

// An AudioBuffer's samples, as they were when it was given to be played.
struct SoundSamples {
    float rate = 44100;
    std::vector<std::vector<float>> channels;   // all as long
    [[nodiscard]] size_t frames() const noexcept { return channels.empty() ? 0 : channels[0].size(); }
};

class AudioGraph {
public:
    static constexpr size_t kQuantum = 128;
    static constexpr int kMaxChannels = 8;

    enum class Kind : uint8_t {
        Destination, Gain, Buffer, Oscillator, Constant, StereoPan, Panner, Biquad, Iir, Delay,
        Convolver, Analyser, Compressor, Shaper, Splitter, Merger, Script, Listener, Silence,
    };
    // How a parameter's told to change (AudioParam's methods).
    enum class Change : uint8_t { Set, Linear, Exponential, Target, Curve };

    // `rate` frames a second. The destination is node 0, the listener node 1.
    AudioGraph(double rate, int channels);
    ~AudioGraph();
    AudioGraph(const AudioGraph&) = delete;
    AudioGraph& operator=(const AudioGraph&) = delete;

    struct ParamSpec { float value = 0, least = -3.4028235e38f, most = 3.4028235e38f; };
    // `n`: a splitter's outputs or a merger's inputs. -1: there are too many.
    int add(Kind kind, const std::vector<ParamSpec>& params, int n = 1);
    // Nothing on the page can reach it any more: it goes once it's not heard either.
    void letGo(int node);
    bool connect(int from, int output, int to, int input);
    bool connectParam(int from, int output, int to, int param);
    // -1: any output, node, input or parameter.
    void disconnect(int from, int output, int to, int input, int param);

    void setParam(int node, int param, float value);
    void change(int node, int param, Change how, double value, double at, double extra, std::vector<float> curve = {});
    void cancel(int node, int param, double at, bool hold);
    [[nodiscard]] float param(int node, int param) const;
    // A setting by its name here: "channelCount", "channelCountMode" (0 max, 1 clamped-max,
    // 2 explicit), "discrete", "type", "loop", "loopStart", "loopEnd", "maxDelay", "refDistance",
    // "maxDistance", "rolloff", "coneInner", "coneOuter", "coneGain", "distance" (0 linear,
    // 1 inverse, 2 exponential), "fftSize", "smoothing", "minDecibels", "maxDecibels",
    // "bufferSize", "inputs", "outputs".
    void set(int node, const std::string& name, double value);
    void setSamples(int node, std::shared_ptr<const SoundSamples> samples, bool normalize);   // (a source's, a convolver's)
    void setCurve(int node, std::vector<float> curve);                                         // (a wave shaper's; empty: none)
    void setWave(int node, std::span<const float> real, std::span<const float> imag, bool normalize);   // (an oscillator's own)
    void setFilter(int node, std::vector<double> forward, std::vector<double> back);
    void start(int node, double when, double offset = 0, double length = -1);
    void stop(int node, double when);
    [[nodiscard]] float reduction(int node) const;   // a compressor's, dB
    // A filter's effect at these frequencies: how much, and the phase.
    void response(int node, std::span<const float> hz, std::span<float> gain, std::span<float> phase) const;
    // What an analyser heard last.
    enum class Look : uint8_t { FloatTime, ByteTime, FloatFrequency, ByteFrequency };
    void look(int node, Look what, std::span<uint8_t> bytes, std::span<float> floats);

    [[nodiscard]] double now() const;   // seconds rendered
    [[nodiscard]] double rate() const noexcept { return rate_; }

    // The next `frames` for speakers at `out_rate`: 16 bits, left and right in turn.
    void fill(int16_t* stereo, size_t frames, int out_rate);
    // The next `frames` as they are (a multiple of kQuantum but for the last), after `out`'s.
    void render(std::vector<std::vector<float>>& out, size_t frames);

    // Sources that have played to their end since, and a ScriptProcessor's blocks to be made:
    // `notice` is called (from the sound's thread, not holding anything) when there's something.
    std::function<void()> notice;
    [[nodiscard]] std::vector<int> ended();
    struct Block { int node = 0; double at = 0; std::vector<std::vector<float>> input; };
    [[nodiscard]] std::vector<Block> blocks();
    void answer(int node, std::vector<std::vector<float>> output);

    [[nodiscard]] size_t size() const;   // nodes there are

    struct Node;   // (web_audio.cc's own)
private:
    struct State;
    void quantum();
    std::unique_ptr<State> s_;
    const double rate_;
};

}  // namespace fbx::xweb
