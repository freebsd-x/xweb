#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "xweb/media_source.h"

namespace fbx::xweb {
namespace {

// Fragmented MP4, made by hand: boxes of what's needed for times.
std::string be(uint64_t v, int bytes) {
    std::string s;
    for (int i = bytes - 1; i >= 0; --i) s += static_cast<char>((v >> (8 * i)) & 0xFF);
    return s;
}
std::string box(const char* type, const std::string& content) { return be(content.size() + 8, 4) + type + content; }
std::string full(int version, uint32_t flags) { return be(static_cast<uint64_t>(version), 1) + be(flags, 3); }

// One track (id 1) of `timescale`, its samples `default_duration` long unless said.
std::string init(uint32_t timescale, uint32_t default_duration) {
    const std::string tkhd = box("tkhd", full(0, 3) + be(0, 4) + be(0, 4) + be(1, 4) + std::string(60, '\0'));
    const std::string mdhd = box("mdhd", full(0, 0) + be(0, 4) + be(0, 4) + be(timescale, 4) + be(0, 4) + be(0, 4));
    const std::string trex = box("trex", full(0, 0) + be(1, 4) + be(1, 4) + be(default_duration, 4) + be(0, 4) + be(0, 4));
    return box("ftyp", "iso5" + be(0, 4)) + box("moov", box("mvhd", full(0, 0) + std::string(96, '\0')) + box("trak", tkhd + box("mdia", mdhd)) +
                                                         box("mvex", trex));
}

// A media segment of `count` samples from `base`: each of the default duration, or those given.
std::string fragment(uint64_t base, uint32_t count, const std::vector<uint32_t>& durations = {}) {
    std::string trun = full(0, durations.empty() ? 0 : 0x100) + be(count, 4);
    for (const uint32_t d : durations) trun += be(d, 4);
    const std::string traf = box("tfhd", full(0, 0) + be(1, 4)) + box("tfdt", full(1, 0) + be(base, 8)) + box("trun", trun);
    return box("moof", box("mfhd", full(0, 0) + be(1, 4)) + box("traf", traf)) + box("mdat", std::string(32, 'x'));
}

using Ranges = std::vector<std::pair<double, double>>;

TEST(MediaSource, RangesFromFragments) {
    MediaStream s("video/mp4");
    ASSERT_TRUE(s.append(init(1000, 100)));
    EXPECT_TRUE(s.buffered().empty());
    ASSERT_TRUE(s.append(fragment(2000, 10)));
    EXPECT_EQ(s.buffered(), (Ranges{{2, 3}}));
    ASSERT_TRUE(s.append(fragment(3000, 5, {200, 200, 200, 200, 200})));   // durations of its own: meets the last
    EXPECT_EQ(s.buffered(), (Ranges{{2, 4}}));
    ASSERT_TRUE(s.append(fragment(6000, 10)));   // a gap
    EXPECT_EQ(s.buffered(), (Ranges{{2, 4}, {6, 7}}));
    ASSERT_TRUE(s.append(fragment(0, 10)));   // before the rest
    EXPECT_EQ(s.buffered(), (Ranges{{0, 1}, {2, 4}, {6, 7}}));
    s.remove(2.5, 3.5);
    EXPECT_EQ(s.buffered(), (Ranges{{0, 1}, {2, 2.5}, {3.5, 4}, {6, 7}}));
}

// timestampOffset moves what's appended after it, in what's buffered and in the bytes the
// decoder reads (each tfdt rewritten); sequence mode puts each fragment after the last.
TEST(MediaSource, TimestampOffset) {
    MediaStream s("video/mp4");
    ASSERT_TRUE(s.append(init(1000, 100)));
    ASSERT_TRUE(s.append(fragment(0, 10), 5.0));
    EXPECT_EQ(s.buffered(), (Ranges{{5, 6}}));
    ASSERT_TRUE(s.append(fragment(0, 10), -1.0));   // (before 0: at 0)
    EXPECT_EQ(s.buffered(), (Ranges{{0, 1}, {5, 6}}));
    // The bytes: the second fragment's tfdt now says 5000.
    std::string got(static_cast<size_t>(s.appended()), '\0');
    std::atomic<bool> cancel{false};
    s.end();
    int64_t at = 0;
    while (at < s.appended()) {
        const int64_t n = s.read(at, reinterpret_cast<uint8_t*>(got.data()) + at, s.appended() - at, cancel);
        if (n <= 0) break;
        at += n;
    }
    const size_t tfdt = got.find("tfdt");
    ASSERT_NE(tfdt, std::string::npos);
    EXPECT_EQ(got.substr(tfdt + 8, 8), be(5000, 8));

    MediaStream q("audio/mp4");
    ASSERT_TRUE(q.append(init(1000, 100)));
    ASSERT_TRUE(q.append(fragment(40000, 10), 0, true));   // the first: where it says
    ASSERT_TRUE(q.append(fragment(90000, 10), 0, true));   // then right after it
    ASSERT_TRUE(q.append(fragment(7000, 5), 0, true));
    EXPECT_EQ(q.buffered(), (Ranges{{40, 42.5}}));
    EXPECT_DOUBLE_EQ(q.offset(), 35.0);   // (the last put at 42: 42 - 7)
}

// What comes a few bytes at a time is read as it would whole.
TEST(MediaSource, BoxesAcrossAppends) {
    MediaStream s("video/mp4");
    const std::string all = init(90000, 3000) + fragment(90000, 30) + fragment(180000, 30);
    for (size_t at = 0; at < all.size(); at += 7) ASSERT_TRUE(s.append(std::string_view(all).substr(at, 7)));
    EXPECT_EQ(s.buffered(), (Ranges{{1, 3}}));
    EXPECT_EQ(s.appended(), static_cast<int64_t>(all.size()));
}

// A reader waits for what hasn't come; at the end it has 0; cancelled, -1.
TEST(MediaSource, ReadsWaitForMore) {
    MediaStream s("video/mp4");
    const std::string first = init(1000, 100);
    ASSERT_TRUE(s.append(first));
    std::atomic<bool> cancel{false};
    uint8_t buf[64];
    EXPECT_EQ(s.read(0, buf, 8, cancel), 8);
    std::atomic<int64_t> got{-2};
    std::thread reader([&] {
        uint8_t b[16];
        got = s.read(static_cast<int64_t>(first.size()), b, 16, cancel);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    EXPECT_EQ(got.load(), -2);   // still waiting
    ASSERT_TRUE(s.append(fragment(0, 1)));
    reader.join();
    EXPECT_EQ(got.load(), 16);
    s.end();
    EXPECT_EQ(s.read(s.appended(), buf, 8, cancel), 0);
    s.append(fragment(100, 1));   // more after all: open again
    std::thread waiting([&] { got = s.read(s.appended(), buf, 8, cancel); });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    cancel = true;
    s.wake();
    waiting.join();
    EXPECT_EQ(got.load(), -1);
}

TEST(MediaSource, NotMp4) {
    MediaStream s("video/mp4");
    EXPECT_FALSE(s.append(std::string("\0\0\0\2abcd", 8)));   // a box smaller than its header
}

TEST(MediaSource, Supports) {
    EXPECT_TRUE(mediaSourceSupports("video/mp4"));
    EXPECT_TRUE(mediaSourceSupports("video/mp4; codecs=\"avc1.42E01E, mp4a.40.2\""));
    EXPECT_TRUE(mediaSourceSupports("audio/mp4;codecs=\"mp4a.40.5\""));
    EXPECT_TRUE(mediaSourceSupports("VIDEO/MP4; codecs=avc1.64001f"));
    EXPECT_FALSE(mediaSourceSupports("video/webm; codecs=\"vp9\""));
    EXPECT_FALSE(mediaSourceSupports("video/mp4; codecs=\"hev1.1.6.L93.B0\""));
    EXPECT_FALSE(mediaSourceSupports("video/mp4; codecs=\"avc1.42E01E, ec-3, vp09.00.10.08\""));
    EXPECT_FALSE(mediaSourceSupports("video/mp2t"));
    EXPECT_FALSE(mediaSourceSupports(""));
}

// Read from a time: the init segment, then from the fragment with that time on; one not
// there yet is waited for.
TEST(MediaSource, ReaderFromATime) {
    MediaStream s("video/mp4");
    const std::string head = init(1000, 100);
    const std::string f0 = fragment(0, 10), f1 = fragment(1000, 10), f2 = fragment(2000, 10);
    ASSERT_TRUE(s.append(head + f0 + f1));
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    const auto readAll = [](const MediaStream::StreamReader& r, size_t n) {
        std::string out(n, '\0');
        size_t got = 0;
        while (got < n) {
            const int64_t k = r(static_cast<int64_t>(got), reinterpret_cast<uint8_t*>(out.data() + got), static_cast<int64_t>(n - got));
            if (k <= 0) break;
            got += static_cast<size_t>(k);
        }
        out.resize(got);
        return out;
    };
    EXPECT_EQ(readAll(s.readerFrom(1.5, cancel), head.size() + f1.size()), head + f1);
    EXPECT_EQ(readAll(s.readerFrom(0, cancel), head.size() + f0.size() + f1.size()), head + f0 + f1);
    // Not come yet: waits for it.
    std::string got;
    std::thread reader([&] { got = readAll(s.readerFrom(2.5, cancel), head.size() + f2.size()); });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    ASSERT_TRUE(s.append(f2));
    reader.join();
    EXPECT_EQ(got, head + f2);
    // At the end, a time after all of it: the last before it.
    s.end();
    EXPECT_EQ(readAll(s.readerFrom(9, cancel), head.size() + f2.size()), head + f2);
}

// A page changing the quality: what follows another initialization segment is a part of its
// own, read from the time the last one came to (youtube.com's, a window made larger).
TEST(MediaSource, PartsByInitializationSegment) {
    MediaStream s("video/mp4");
    const std::string low = init(1000, 100), high = init(2000, 100);
    const std::string l0 = fragment(0, 10), l1 = fragment(1000, 10), l2 = fragment(2000, 10);   // a second each
    const std::string h1 = fragment(2000, 20), h2 = fragment(4000, 20), h3 = fragment(6000, 20);
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    auto parts = std::make_shared<MediaStream::Parts>();
    const auto readAll = [](const MediaStream::StreamReader& r) {   // until it stops
        std::string out;
        char buf[50];
        for (int64_t n; (n = r(static_cast<int64_t>(out.size()), reinterpret_cast<uint8_t*>(buf), sizeof buf)) > 0;) out.append(buf, static_cast<size_t>(n));
        return out;
    };
    // The same initialization segment again isn't another part.
    ASSERT_TRUE(s.append(low + l0 + low + l1 + l2));
    // One that's only begun to come, and then one in its place: the last is the part's.
    ASSERT_TRUE(s.append(high.substr(0, 12)));
    std::string got;
    std::thread reader([&] { got = readAll(s.firstPart(cancel, parts)); });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    ASSERT_TRUE(s.append(high.substr(12)));
    ASSERT_TRUE(s.append(high + h1 + h2));
    reader.join();
    EXPECT_EQ(got, low + l0 + low + l1 + l2);
    // Going on at 3 s: not come in the new one yet, nor after; so from where that stopped.
    auto next = s.nextPart(3, cancel, parts);
    ASSERT_TRUE(next);
    ASSERT_TRUE(s.append(h3));
    s.end();
    EXPECT_EQ(readAll(next), high + h1 + h2 + h3);
    EXPECT_FALSE(s.nextPart(4, cancel, parts));   // (the end, not a part)
    // From the fragment with the time, and the last appended of two.
    EXPECT_EQ(readAll(s.partFrom(0.5, cancel, parts)), low + l0 + low + l1 + l2);
    next = s.nextPart(2, cancel, parts);
    ASSERT_TRUE(next);
    EXPECT_EQ(readAll(next), high + h2 + h3);
    // Nothing at that time: the soonest after it.
    EXPECT_EQ(readAll(s.partFrom(0.5, cancel, parts)), low + l0 + low + l1 + l2);
    EXPECT_EQ(readAll(s.nextPart(-0.5, cancel, parts)), low + l0 + low + l1 + l2);
    // Asked for the same time again (what had it gave no picture): from where it stopped.
    EXPECT_EQ(readAll(s.nextPart(-0.5, cancel, parts)), high + h1 + h2 + h3);
}

// Which buffer the pictures come from, and the sound when it's apart from them.
TEST(MediaSource, StreamsForPicturesAndSound) {
    MediaSourceStreams both;
    both.buffers.push_back(std::make_shared<MediaStream>("audio/mp4; codecs=mp4a.40.2"));
    both.buffers.push_back(std::make_shared<MediaStream>("video/mp4; codecs=avc1.64001f"));
    EXPECT_EQ(both.videoStream(), both.buffers[1]);
    EXPECT_EQ(both.audioStream(), both.buffers[0]);
    MediaSourceStreams together;   // one buffer with both: its own sound
    together.buffers.push_back(std::make_shared<MediaStream>("video/mp4; codecs=\"avc1.64001f, mp4a.40.2\""));
    EXPECT_EQ(together.videoStream(), together.buffers[0]);
    EXPECT_EQ(together.audioStream(), nullptr);
    MediaSourceStreams sound_only;
    sound_only.buffers.push_back(std::make_shared<MediaStream>("audio/mp4"));
    EXPECT_EQ(sound_only.videoStream(), sound_only.buffers[0]);
    EXPECT_EQ(sound_only.audioStream(), nullptr);
}

// Protected media: the key IDs its initialization segment says, and its PSSH boxes, told once.
TEST(MediaStream, ProtectedMediaSaysItsKeys) {
    const std::string id = "0123456789abcdef";
    const std::string tenc = box("tenc", full(0, 0) + be(0, 2) + be(1, 1) + be(8, 1) + id);
    const auto entry = [&](const char* type, size_t before) { return box(type, std::string(before, '\0') + box("avcC", "xx") + box("sinf", box("frma", "avc1") + box("schi", tenc))); };
    const auto segment = [&](const std::string& entries, const std::string& more) {
        return box("ftyp", "iso5" + be(0, 4)) +
               box("moov", box("trak", box("mdia", box("minf", box("stbl", box("stsd", full(0, 0) + be(1, 4) + entries))))) + more);
    };
    const std::string pssh = box("pssh", full(1, 0) + std::string(16, 's') + be(1, 4) + id + be(0, 4));

    MediaStream plain("video/mp4");
    ASSERT_TRUE(plain.append(segment(box("avc1", std::string(78, '\0')), "")));
    EXPECT_TRUE(plain.keyIds().empty());
    EXPECT_FALSE(plain.takeProtection());

    for (const auto& [type, before] : {std::pair{"encv", size_t{78}}, std::pair{"enca", size_t{28}}}) {
        MediaStream s("video/mp4");
        ASSERT_TRUE(s.append(segment(entry(type, before), pssh)));
        const auto ids = s.keyIds();
        ASSERT_EQ(ids.size(), 1u) << type;
        EXPECT_EQ(std::string(ids[0].begin(), ids[0].end()), id);
        const auto told = s.takeProtection();
        ASSERT_TRUE(told);
        EXPECT_EQ(told->pssh, pssh);
        EXPECT_EQ(told->ids.size(), 1u);
        EXPECT_FALSE(s.takeProtection());   // (once)
        ASSERT_TRUE(s.append(box("moof", pssh)));
        EXPECT_TRUE(s.takeProtection());    // new keys on the way
    }
    // Cut short anywhere inside: no more is read than there is.
    const std::string whole = segment(entry("enca", 28), pssh);
    for (size_t n = 60; n < whole.size(); n += 3) {
        std::string cut = whole.substr(24, n - 24);
        cut.replace(0, 4, be(cut.size(), 4));
        MediaStream s("audio/mp4");
        (void)s.append(cut);
    }
}

}  // namespace
}  // namespace fbx::xweb
