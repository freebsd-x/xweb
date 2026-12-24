// What a page's gradients, shadows, SVGs and tinted masks look like, drawn on the CPU: kept by
// what they show, so that the next paint needn't draw them again.

#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>

#include "xweb/paint.h"

namespace fbx::xweb {

class RasterCache {
public:
    using Clock = std::chrono::steady_clock;
    struct Entry {
        Raster raster;
        uint32_t id = 0;
        uint64_t used = 0;
        uint64_t frame = 0;    // the last paint that put its pixels in a display list
        uint32_t paints = 1;   // how many have
        Clock::time_point at{};   // when the last did
        [[nodiscard]] uint64_t pixels() const noexcept { return static_cast<uint64_t>(raster.width) * raster.height; }
    };
    // One that a single paint used is most often an animation's frame, never to be seen
    // again (naver.com's gradients left 550 in its first five seconds, 39 MB for good): it
    // goes after so long, or sooner when there are more than so many pixels of them. (Some
    // are used again: a spinner's frames each turn, a shadow at each quarter pixel of a scroll.)
    static constexpr auto kPassing = std::chrono::seconds(5);
    static constexpr auto kSweepEvery = std::chrono::seconds(1);
    static constexpr uint64_t kMaxPassingPixels = 8'000'000;   // 32 MB

    explicit RasterCache(uint64_t max_pixels) : max_pixels_(max_pixels) {}

    // A paint begins. What the last one used may still be in this one.
    void beginPaint(Clock::time_point now) {
        ++frame_;
        now_ = now;
        if (!sweep_at_ && !entries_.empty()) sweep_at_ = now + kPassing;
    }
    // The one kept for `key`, now used by this paint; null: none.
    const Entry* find(const std::string& key) {
        const auto it = entries_.find(key);
        if (it == entries_.end()) return nullptr;
        Entry& e = it->second;
        e.used = ++clock_;
        e.at = now_;
        if (e.frame != frame_) {
            e.frame = frame_;
            ++e.paints;
        }
        return &e;
    }
    // A new one, used by this paint. Past a budget the longest unused go; never one this
    // paint has already handed to the display list, whose pixels are yet to be read. So what
    // find() and add() return is good till the next paint, whatever is added meanwhile (a
    // drawing may be made of others): entries don't move.
    const Entry& add(const std::string& key, Raster raster, uint32_t id) {
        if (const auto was = entries_.find(key); was != entries_.end()) erase(was);
        Entry& e = entries_[key];
        e.raster = std::move(raster);
        e.id = id;
        e.used = ++clock_;
        e.frame = frame_;
        e.at = now_;
        pixels_ += e.pixels();
        if (!sweep_at_) sweep_at_ = now_ + kPassing;
        while (pixels_ > max_pixels_ && eraseOldest([&](const Entry& x) { return x.frame != frame_; })) {}
        // (Not the last paint's: this one may be coming to them.)
        const auto passing = [&](const Entry& x) { return x.paints == 1 && x.frame + 1 < frame_; };
        uint64_t many = 0;
        for (const auto& [k, x] : entries_)
            if (passing(x)) many += x.pixels();
        while (many > kMaxPassingPixels) {
            const uint64_t before = pixels_;
            if (!eraseOldest(passing)) break;
            many -= before - pixels_;
        }
        return e;
    }
    // Between paints: lets go of those one paint used, long enough ago. How long till it
    // should be asked again, if there's anything to wait for.
    std::optional<Clock::duration> sweep(Clock::time_point now) {
        if (!sweep_at_) return std::nullopt;
        if (now < *sweep_at_) return *sweep_at_ - now;
        sweep_at_.reset();
        for (auto it = entries_.begin(); it != entries_.end();) {
            const Entry& e = it->second;
            const auto here = it++;
            if (e.paints != 1 || e.frame == frame_) continue;   // (what's on the screen stays)
            if (now - e.at >= kPassing) erase(here);
            else if (!sweep_at_ || e.at + kPassing < *sweep_at_) sweep_at_ = e.at + kPassing;
        }
        if (!sweep_at_) return std::nullopt;
        sweep_at_ = std::max(*sweep_at_, now + kSweepEvery);   // (some together, not each frame's alone)
        return *sweep_at_ - now;
    }
    void clear() {
        entries_.clear();
        pixels_ = 0;
        sweep_at_.reset();
    }
    [[nodiscard]] size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] uint64_t pixels() const noexcept { return pixels_; }

private:
    using Entries = std::map<std::string, Entry>;
    void erase(Entries::iterator it) {
        pixels_ -= it->second.pixels();
        entries_.erase(it);
    }
    template <typename Which>
    bool eraseOldest(const Which& which) {
        auto oldest = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it)
            if (which(it->second) && (oldest == entries_.end() || it->second.used < oldest->second.used)) oldest = it;
        if (oldest == entries_.end()) return false;
        erase(oldest);
        return true;
    }

    Entries entries_;
    const uint64_t max_pixels_;
    uint64_t pixels_ = 0, clock_ = 0, frame_ = 0;
    Clock::time_point now_{};
    std::optional<Clock::time_point> sweep_at_;
};

}  // namespace fbx::xweb
