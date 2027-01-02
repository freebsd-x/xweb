#pragma once

// Media Source Extensions: what a page's script appends to a SourceBuffer, kept here as
// one byte stream (its initialization segment, then its media segments, in the order
// they came) for the browser's decoder to read as it plays. Fragmented MP4: what each
// media segment holds is worked out from its boxes, for `buffered`.
//
// Appended to on the page's thread; read on a decoder's, which waits for what hasn't
// come yet.

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fbx::xweb {

// Protected media (ISO Common Encryption): what a key is known by, and one of them. A page
// gives its players keys through Encrypted Media Extensions, by the Clear Key system.
using MediaKeyId = std::array<uint8_t, 16>;
struct MediaKey {
    MediaKeyId id{}, key{};
    bool operator==(const MediaKey&) const = default;
};

class MediaStream {
public:
    explicit MediaStream(std::string mime) : mime_(std::move(mime)) {}

    // What it was made for ("video/mp4; codecs=...").
    [[nodiscard]] const std::string& mime() const noexcept { return mime_; }
    [[nodiscard]] bool video() const noexcept { return mime_.rfind("video/", 0) == 0; }

    // More of it. False if what came isn't fragmented MP4 as far as it was read (the
    // page's SourceBuffer then has an error).
    // `offset` (seconds, SourceBuffer.timestampOffset): added to each fragment's times as
    // it's parsed (its tfdt rewritten, so the decoder has them too). `sequence` (its mode):
    // each fragment put where the last ended instead, the offset changed to say so.
    bool append(std::string_view bytes, double offset = 0, bool sequence = false);
    // The offset as it is now (moved by fragments appended in sequence mode).
    [[nodiscard]] double offset() const;
    // No more will come (endOfStream()): a reader at the end has it all.
    void end();
    // What's in it, as time ranges (seconds), merged where they meet.
    [[nodiscard]] std::vector<std::pair<double, double>> buffered() const;
    // Those times taken out of what it says it has (SourceBuffer.remove()). (The bytes
    // stay, for a reader that's on its way through them.)
    void remove(double start, double end);

    // Up to `size` bytes at `offset` into `out`, waiting for them to come: how many; 0 at
    // the end (it's ended and all's been read); -1 once `cancel` is set (and wake()
    // called) or the bytes there were let go of.
    int64_t read(int64_t offset, uint8_t* out, int64_t size, const std::atomic<bool>& cancel);
    // A reader waiting is to look at its `cancel` again.
    void wake();

    // A reader of the stream as if it began at time `seconds`: the initialization segment
    // its fragment follows, then the bytes from that fragment on (read as read() does).
    // Its first read waits for a fragment with that time to come (or the end: then the
    // last before it). For seeking.
    using StreamReader = std::function<int64_t(int64_t offset, uint8_t* out, int64_t size)>;
    [[nodiscard]] StreamReader readerFrom(double seconds, std::shared_ptr<const std::atomic<bool>> cancel);

    // For a decoder that reads the stream a part at a time: each part is what follows an
    // initialization segment other than the last one's (another quality, its parameters
    // its own). Its readers stop (0) where the next part begins. One Parts for a decoder's
    // readers, used on its thread only.
    struct Parts {
        size_t next = 0;        // the initialization segment the last reader stopped at (0: none)
        double asked = -1;      // the time nextPart() was last asked for
    };
    [[nodiscard]] StreamReader partFrom(double seconds, std::shared_ptr<const std::atomic<bool>> cancel, std::shared_ptr<Parts> parts);
    // (From the stream's beginning.)
    [[nodiscard]] StreamReader firstPart(std::shared_ptr<const std::atomic<bool>> cancel, std::shared_ptr<Parts> parts);
    // After a reader stopped: one from `seconds` on, in the last appended of what has that
    // time, else in what comes soonest after it, else from where that one stopped. Nothing
    // if it didn't stop for a part, but at the end. (Never waits to choose.)
    [[nodiscard]] StreamReader nextPart(double seconds, std::shared_ptr<const std::atomic<bool>> cancel, std::shared_ptr<Parts> parts);

    // The key IDs its initialization segments say its samples are locked with (none: it
    // isn't protected).
    [[nodiscard]] std::vector<MediaKeyId> keyIds() const;
    // What the page is to be told of its protection ("encrypted"), once each time some has
    // come: its "pssh" boxes, whole and one after another, and the key IDs (either may be
    // empty). Nothing if there's nothing new.
    struct Protection {
        std::string pssh;
        std::vector<MediaKeyId> ids;
    };
    [[nodiscard]] std::optional<Protection> takeProtection();

    // How many bytes have come (and been let go of: the first ones, once far behind a reader).
    [[nodiscard]] int64_t appended() const;

private:
    void parse();   // the boxes that have come in whole since the last time

    const std::string mime_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::string bytes_;   // from base_ on
    int64_t base_ = 0;
    int64_t parsed_ = 0;     // (an offset) where the next top-level box starts
    int64_t read_to_ = 0;    // the furthest a reader has read
    bool ended_ = false, broken_ = false;
    double offset_ = 0;          // timestampOffset, as of the last append
    bool sequence_ = false;
    double group_end_ = -1;      // (sequence mode) where the last fragment ended; -1: none yet
    // From the initialization segment: each track's timescale and default sample duration.
    struct Track {
        uint32_t timescale = 0;
        uint32_t default_duration = 0;
    };
    std::map<uint32_t, Track> tracks_;
    std::vector<std::pair<double, double>> ranges_;   // in order, not touching
    void addRange(double start, double end);
    std::vector<MediaKeyId> key_ids_;       // of every initialization segment so far
    std::optional<Protection> protection_;   // not told of yet
    void noteProtection(std::string_view moov);
    // Each initialization segment (its boxes up to the first fragment after it), and each
    // fragment: where its moof starts, its times, the init segment it follows.
    std::vector<std::string> inits_;
    std::vector<int64_t> inits_at_;   // where each begins
    struct Fragment {
        int64_t offset;
        double start, end;
        size_t init;
    };
    std::vector<Fragment> fragments_;
    bool init_open_ = false;   // (boxes before a fragment, since the last: the init segment's)
    // `n` bytes of bytes_ at `offset`, given to a reader (mu_ held).
    int64_t give(int64_t offset, uint8_t* out, int64_t n);
    int64_t readPart(size_t init, int64_t offset, uint8_t* out, int64_t size, const std::atomic<bool>& cancel, Parts& parts);
    // The fragment to read from for `seconds` (of those not let go of), if one has come.
    [[nodiscard]] const Fragment* fragmentFor(double seconds) const;
};

// A page's MediaSource: its SourceBuffers' streams, by the order they were added.
struct MediaSourceStreams {
    std::mutex mu;
    std::vector<std::shared_ptr<MediaStream>> buffers;
    // The one the pictures come from (the first for video/, else the first).
    [[nodiscard]] std::shared_ptr<MediaStream> videoStream() {
        std::lock_guard<std::mutex> lock(mu);
        for (const auto& b : buffers)
            if (b->video()) return b;
        return buffers.empty() ? nullptr : buffers.front();
    }
    // The sound's, when it's in a buffer apart from the pictures' (the first audio/ one,
    // with a video/ one too); else none.
    [[nodiscard]] std::shared_ptr<MediaStream> audioStream() {
        std::lock_guard<std::mutex> lock(mu);
        bool pictures = false;
        std::shared_ptr<MediaStream> sound;
        for (const auto& b : buffers) {
            if (b->video()) pictures = true;
            else if (!sound && b->mime().rfind("audio/", 0) == 0) sound = b;
        }
        return pictures ? sound : nullptr;
    }
};

// Whether a SourceBuffer may be made for this type (MediaSource.isTypeSupported):
// fragmented MP4 of what FFmpeg here decodes (H.264, H.265, AV1 and VP9 pictures; AAC,
// MP3, Opus, AC-3 sound).
[[nodiscard]] bool mediaSourceSupports(std::string_view type);

}  // namespace fbx::xweb
