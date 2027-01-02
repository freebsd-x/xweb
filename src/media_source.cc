#include "xweb/media_source.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace fbx::xweb {

namespace {

// Big-endian fields, read where there are enough bytes (else 0, and `ok` cleared).
struct Reader {
    const uint8_t* p;
    size_t n, at = 0;
    bool ok = true;
    uint64_t take(size_t bytes) {
        if (at + bytes > n) {
            ok = false;
            at = n;
            return 0;
        }
        uint64_t v = 0;
        for (size_t i = 0; i < bytes; ++i) v = v << 8 | p[at + i];
        at += bytes;
        return v;
    }
    void skip(size_t bytes) {
        if (at + bytes > n) ok = false;
        at = std::min(n, at + bytes);
    }
};

// Each child box of `content`: f(type, its content).
template <typename F>
void eachBox(std::string_view content, F&& f) {
    size_t at = 0;
    while (at + 8 <= content.size()) {
        Reader r{reinterpret_cast<const uint8_t*>(content.data()) + at, content.size() - at};
        uint64_t size = r.take(4);
        const std::string_view type = content.substr(at + 4, 4);
        r.skip(4);
        if (size == 1) size = r.take(8);
        else if (size == 0) size = content.size() - at;
        if (!r.ok || size < r.at || size > content.size() - at) return;
        f(type, content.substr(at + r.at, size - r.at));
        at += size;
    }
}

// A "pssh" box, whole again from its content.
void notePssh(std::optional<MediaStream::Protection>& into, std::string_view content) {
    if (!into) into.emplace();
    const auto size = static_cast<uint32_t>(content.size() + 8);
    if (into->pssh.size() + size > 1u << 20) return;
    for (int shift = 24; shift >= 0; shift -= 8) into->pssh += static_cast<char>(size >> shift & 0xFF);
    into->pssh += "pssh";
    into->pssh += content;
}

// The key ID a sample entry's ("encv", "enca") protection says ("sinf" > "schi" > "tenc").
std::optional<MediaKeyId> keyIdOf(std::string_view type, std::string_view entry) {
    // (What's before its boxes: a picture's 78 bytes; a sound's 28, more in QuickTime's own.)
    size_t before = 78;
    if (type == "enca") {
        if (entry.size() < 28) return std::nullopt;
        const int version = static_cast<uint8_t>(entry[8]) << 8 | static_cast<uint8_t>(entry[9]);
        before = version == 1 ? 44 : version == 2 ? 64 : 28;
    }
    if (entry.size() < before) return std::nullopt;
    std::optional<MediaKeyId> id;
    eachBox(entry.substr(before), [&](std::string_view t, std::string_view sinf) {
        if (t != "sinf") return;
        eachBox(sinf, [&](std::string_view t2, std::string_view schi) {
            if (t2 != "schi") return;
            eachBox(schi, [&](std::string_view t3, std::string_view tenc) {
                // Version and flags, two bytes of pattern, whether it's protected, its IV's size.
                if (t3 != "tenc" || tenc.size() < 24 || tenc[6] == 0) return;
                std::copy_n(reinterpret_cast<const uint8_t*>(tenc.data()) + 8, 16, id.emplace().begin());
            });
        });
    });
    return id;
}

}  // namespace

void MediaStream::noteProtection(std::string_view moov) {
    std::vector<MediaKeyId> ids;
    eachBox(moov, [&](std::string_view t, std::string_view c) {
        if (t == "pssh") return notePssh(protection_, c);
        if (t != "trak") return;
        // trak > mdia > minf > stbl > stsd, whose entries come after 8 bytes.
        constexpr std::string_view kWay[] = {"mdia", "minf", "stbl", "stsd"};
        const auto down = [&](const auto& self, std::string_view in, size_t step) -> void {
            eachBox(in, [&](std::string_view t2, std::string_view c2) {
                if (step < std::size(kWay)) {
                    if (t2 == kWay[step]) self(self, step + 1 == std::size(kWay) ? c2.substr(std::min<size_t>(8, c2.size())) : c2, step + 1);
                } else if (t2 == "encv" || t2 == "enca") {
                    if (const auto id = keyIdOf(t2, c2)) ids.push_back(*id);
                }
            });
        };
        down(down, c, 0);
    });
    if (ids.empty()) return;
    if (!protection_) protection_.emplace();
    for (const MediaKeyId& id : ids) {
        if (std::ranges::find(protection_->ids, id) == protection_->ids.end()) protection_->ids.push_back(id);
        if (std::ranges::find(key_ids_, id) == key_ids_.end()) key_ids_.push_back(id);
    }
}

std::vector<MediaKeyId> MediaStream::keyIds() const {
    std::lock_guard<std::mutex> lock(mu_);
    return key_ids_;
}

std::optional<MediaStream::Protection> MediaStream::takeProtection() {
    std::lock_guard<std::mutex> lock(mu_);
    return std::exchange(protection_, std::nullopt);
}

double MediaStream::offset() const {
    std::lock_guard<std::mutex> lock(mu_);
    return offset_;
}

bool MediaStream::append(std::string_view bytes, double offset, bool sequence) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (ended_) ended_ = false;   // (appending after endOfStream() opens it again)
        // (XWEB_NO_MSE_OFFSET=1: appended as they are, for telling what the offset did.)
        static const bool no_offset = std::getenv("XWEB_NO_MSE_OFFSET") != nullptr;
        offset_ = std::isfinite(offset) && !no_offset ? offset : 0;
        sequence_ = sequence && !no_offset;
        if (std::getenv("XWEB_DEBUG_MSE") && offset_ != 0) std::fprintf(stderr, "[mse] %s offset %.4f%s\n", mime_.c_str(), offset_, sequence_ ? " (sequence)" : "");
        bytes_.append(bytes);
        parse();
    }
    cv_.notify_all();
    std::lock_guard<std::mutex> lock(mu_);
    return !broken_;
}

void MediaStream::end() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        ended_ = true;
    }
    cv_.notify_all();
}

void MediaStream::wake() { cv_.notify_all(); }

int64_t MediaStream::appended() const {
    std::lock_guard<std::mutex> lock(mu_);
    return base_ + static_cast<int64_t>(bytes_.size());
}

std::vector<std::pair<double, double>> MediaStream::buffered() const {
    std::lock_guard<std::mutex> lock(mu_);
    return ranges_;
}

void MediaStream::addRange(double start, double end) {
    if (!(end > start)) return;
    // (Within a millisecond: the same place, as rounding has it.)
    constexpr double kSlack = 0.001;
    std::vector<std::pair<double, double>> out;
    bool placed = false;
    for (const auto& r : ranges_) {
        if (r.second + kSlack < start) {
            out.push_back(r);
        } else if (end + kSlack < r.first) {
            if (!placed) out.emplace_back(start, end), placed = true;
            out.push_back(r);
        } else {
            start = std::min(start, r.first);
            end = std::max(end, r.second);
        }
    }
    if (!placed) out.emplace_back(start, end);
    std::sort(out.begin(), out.end());
    ranges_ = std::move(out);
}

void MediaStream::remove(double start, double end) {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::pair<double, double>> out;
    for (const auto& r : ranges_) {
        if (r.second <= start || r.first >= end) {
            out.push_back(r);
            continue;
        }
        if (r.first < start) out.emplace_back(r.first, start);
        if (r.second > end) out.emplace_back(end, r.second);
    }
    ranges_ = std::move(out);
}

// A box of a media segment, not of an initialization segment.
static bool ofMedia(std::string_view type) {
    return type == "moof" || type == "mdat" || type == "styp" || type == "sidx" || type == "emsg" || type == "prft";
}

void MediaStream::parse() {
    for (;;) {
        const size_t at = static_cast<size_t>(parsed_ - base_);
        if (bytes_.size() < at + 8) return;
        Reader r{reinterpret_cast<const uint8_t*>(bytes_.data()) + at, bytes_.size() - at};
        uint64_t size = r.take(4);
        const std::string type = bytes_.substr(at + 4, 4);
        r.skip(4);
        if (size == 1) {
            size = r.take(8);
            if (!r.ok) return;   // (its size hasn't all come)
        }
        if (size == 0) return;   // to the end of the stream: nothing after it to find
        if (size < r.at) {
            broken_ = true;
            return;
        }
        if (bytes_.size() - at < size) return;   // not all here yet
        const std::string_view content(bytes_.data() + at + r.at, size - r.at);
        // The boxes of an initialization segment (ftyp, moov...), kept for seeking.
        if (!ofMedia(type)) {
            if (!init_open_) {
                inits_.emplace_back();
                inits_at_.push_back(parsed_);
            } else if (type == "ftyp") {
                inits_.back().clear();   // (another before any fragment: that one's for nothing)
            }
            init_open_ = true;
            inits_.back().append(bytes_.data() + at, static_cast<size_t>(size));
        } else if (type == "moof") {
            init_open_ = false;
        }
        if (type == "moov") {
            noteProtection(content);
            eachBox(content, [this](std::string_view t, std::string_view c) {
                if (t == "trak") {
                    uint32_t id = 0, scale = 0;
                    eachBox(c, [&](std::string_view t2, std::string_view c2) {
                        Reader b{reinterpret_cast<const uint8_t*>(c2.data()), c2.size()};
                        if (t2 == "tkhd") {
                            const uint64_t version = b.take(1);
                            b.skip(3 + (version == 1 ? 16 : 8));
                            id = static_cast<uint32_t>(b.take(4));
                        } else if (t2 == "mdia") {
                            eachBox(c2, [&](std::string_view t3, std::string_view c3) {
                                if (t3 != "mdhd") return;
                                Reader m{reinterpret_cast<const uint8_t*>(c3.data()), c3.size()};
                                const uint64_t version = m.take(1);
                                m.skip(3 + (version == 1 ? 16 : 8));
                                scale = static_cast<uint32_t>(m.take(4));
                            });
                        }
                    });
                    if (id && scale) tracks_[id].timescale = scale;
                } else if (t == "mvex") {
                    eachBox(c, [this](std::string_view t2, std::string_view c2) {
                        if (t2 != "trex") return;
                        Reader b{reinterpret_cast<const uint8_t*>(c2.data()), c2.size()};
                        b.skip(4);
                        const auto id = static_cast<uint32_t>(b.take(4));
                        b.skip(4);
                        const auto duration = static_cast<uint32_t>(b.take(4));
                        if (b.ok && id) tracks_[id].default_duration = duration;
                    });
                }
            });
        } else if (type == "moof") {
            // Each track fragment's times: where it starts (tfdt) and its samples' durations.
            bool first = true;
            eachBox(content, [this, &first](std::string_view t, std::string_view c) {
                if (t == "pssh") notePssh(protection_, c);   // (keys changed on the way)
                if (t != "traf") return;
                uint32_t id = 0, default_duration = 0;
                uint64_t start = 0, duration = 0;
                bool have_start = false, have_id = false, start_wide = false;
                size_t start_at = 0;   // where in bytes_ its tfdt's time is
                eachBox(c, [&](std::string_view t2, std::string_view c2) {
                    Reader b{reinterpret_cast<const uint8_t*>(c2.data()), c2.size()};
                    if (t2 == "tfhd") {
                        b.skip(1);
                        const uint64_t flags = b.take(3);
                        id = static_cast<uint32_t>(b.take(4));
                        have_id = b.ok;
                        if (flags & 0x01) b.skip(8);
                        if (flags & 0x02) b.skip(4);
                        if (flags & 0x08) default_duration = static_cast<uint32_t>(b.take(4));
                    } else if (t2 == "tfdt") {
                        const uint64_t version = b.take(1);
                        b.skip(3);
                        start_at = static_cast<size_t>(c2.data() - bytes_.data()) + 4;
                        start_wide = version == 1;
                        start = b.take(start_wide ? 8 : 4);
                        have_start = b.ok;
                    } else if (t2 == "trun") {
                        b.skip(1);
                        const uint64_t flags = b.take(3);
                        const uint64_t count = b.take(4);
                        if (flags & 0x01) b.skip(4);
                        if (flags & 0x04) b.skip(4);
                        const size_t per = 4 * (((flags & 0x100) != 0) + ((flags & 0x200) != 0) + ((flags & 0x400) != 0) + ((flags & 0x800) != 0));
                        if (!(flags & 0x100)) {
                            const auto track = tracks_.find(id);
                            const uint32_t d = default_duration ? default_duration : track != tracks_.end() ? track->second.default_duration : 0;
                            duration += count * d;
                            return;
                        }
                        for (uint64_t i = 0; i < count && b.ok; ++i) {
                            duration += b.take(4);
                            b.skip(per - 4);
                        }
                    }
                });
                if (!have_id || !have_start) return;
                const auto track = tracks_.find(id);
                if (track == tracks_.end() || track->second.timescale == 0) return;
                const double scale = track->second.timescale;
                // Sequence mode: this fragment (its first track's) where the last one ended.
                if (sequence_ && first && group_end_ >= 0) offset_ = group_end_ - static_cast<double>(start) / scale;
                // Moved by the offset: the time rewritten where it is (as far as it fits).
                if (offset_ != 0) {
                    const int64_t moved = std::max<int64_t>(0, static_cast<int64_t>(start) + std::llround(offset_ * scale));
                    if (start_wide || moved <= 0xFFFFFFFFll) {
                        const int width = start_wide ? 8 : 4;
                        for (int i = 0; i < width; ++i)
                            bytes_[start_at + static_cast<size_t>(i)] = static_cast<char>(static_cast<uint64_t>(moved) >> (8 * (width - 1 - i)) & 0xFF);
                        start = static_cast<uint64_t>(moved);
                    }
                }
                if (!first) return;   // (the times of the first track's are the fragment's)
                first = false;
                if (sequence_) group_end_ = static_cast<double>(start + duration) / scale;
                addRange(static_cast<double>(start) / scale, static_cast<double>(start + duration) / scale);
                if (!inits_.empty())
                    fragments_.push_back({parsed_, static_cast<double>(start) / scale, static_cast<double>(start + duration) / scale, inits_.size() - 1});
            });
        }
        static const bool dbg = std::getenv("XWEB_DEBUG_MSE") != nullptr;
        if (dbg && type != "mdat") std::fprintf(stderr, "[mse] %s: %s at %lld (%llu bytes)%s\n", mime_.c_str(), type.c_str(), static_cast<long long>(parsed_),
                                                static_cast<unsigned long long>(size),
                                                type == "moof" && !fragments_.empty() && fragments_.back().offset == parsed_
                                                    ? (" " + std::to_string(fragments_.back().start) + "-" + std::to_string(fragments_.back().end)).c_str() : "");
        parsed_ += static_cast<int64_t>(size);
    }
}

const MediaStream::Fragment* MediaStream::fragmentFor(double seconds) const {
    // The last appended with that time (a page appends again what it wants instead),
    // else, at the end, the last before it.
    const Fragment* before = nullptr;
    for (auto it = fragments_.rbegin(); it != fragments_.rend(); ++it) {
        if (it->offset < base_) continue;   // let go of
        if (it->start <= seconds + 0.001 && seconds < it->end) return &*it;
        if (it->start <= seconds && (!before || it->start > before->start)) before = &*it;
    }
    return ended_ ? before : nullptr;
}

MediaStream::StreamReader MediaStream::readerFrom(double seconds, std::shared_ptr<const std::atomic<bool>> cancel) {
    return partFrom(seconds, std::move(cancel), nullptr);
}

// (Without `parts`: straight on through the stream.)
MediaStream::StreamReader MediaStream::partFrom(double seconds, std::shared_ptr<const std::atomic<bool>> cancel, std::shared_ptr<Parts> parts) {
    if (parts) *parts = {};
    struct State {
        bool resolved = false;
        size_t at = 0;   // (which initialization segment)
        std::string init;
        int64_t from = 0;
    };
    auto state = std::make_shared<State>();
    return [this, seconds, cancel, state, parts](int64_t offset, uint8_t* out, int64_t size) -> int64_t {
        if (!state->resolved) {
            std::unique_lock<std::mutex> lock(mu_);
            for (;;) {
                if (cancel->load()) return -1;
                if (const Fragment* f = fragmentFor(seconds)) {
                    if (std::getenv("XWEB_DEBUG_MSE"))
                        std::fprintf(stderr, "[mse] %s: from %.3f: the fragment %.3f-%.3f at %lld after init %zu (of %zu)\n", mime_.c_str(), seconds, f->start, f->end,
                                     static_cast<long long>(f->offset), f->init, inits_.size());
                    state->init = inits_[f->init];
                    state->at = f->init;
                    state->from = f->offset;
                    break;
                }
                if (ended_) return 0;   // nothing there, and nothing more to come
                cv_.wait_for(lock, std::chrono::milliseconds(100));
            }
            state->resolved = true;
        }
        const auto init = static_cast<int64_t>(state->init.size());
        if (offset < init) {
            const int64_t n = std::min(size, init - offset);
            std::memcpy(out, state->init.data() + offset, static_cast<size_t>(n));
            return n;
        }
        if (parts) return readPart(state->at, state->from + (offset - init), out, size, *cancel, *parts);
        return read(state->from + (offset - init), out, size, *cancel);
    };
}

int64_t MediaStream::read(int64_t offset, uint8_t* out, int64_t size, const std::atomic<bool>& cancel) {
    std::unique_lock<std::mutex> lock(mu_);
    for (;;) {
        if (cancel.load() || offset < base_) return -1;
        const int64_t have = base_ + static_cast<int64_t>(bytes_.size());
        if (offset < have) {
            return give(offset, out, std::min(size, have - offset));
        }
        if (ended_) return 0;
        cv_.wait_for(lock, std::chrono::milliseconds(100));
    }
}

int64_t MediaStream::give(int64_t offset, uint8_t* out, int64_t n) {
    std::memcpy(out, bytes_.data() + (offset - base_), static_cast<size_t>(n));
    read_to_ = std::max(read_to_, offset + n);
    // Far behind the reader (and the parsing): let go of, a stretch at a time.
    constexpr int64_t kKeep = 8 << 20, kLetGo = 48 << 20;
    if (static_cast<int64_t>(bytes_.size()) > kLetGo) {
        const int64_t drop = std::min(read_to_ - kKeep, parsed_) - base_;
        if (drop > kKeep) {
            bytes_.erase(0, static_cast<size_t>(drop));
            base_ += drop;
        }
    }
    return n;
}

// As read(), in the part after initialization segment `init`: 0 where the next one begins.
int64_t MediaStream::readPart(size_t init, int64_t offset, uint8_t* out, int64_t size, const std::atomic<bool>& cancel, Parts& parts) {
    std::unique_lock<std::mutex> lock(mu_);
    for (;;) {
        if (cancel.load() || offset < base_) return -1;
        const int64_t have = base_ + static_cast<int64_t>(bytes_.size());
        int64_t upto = have;
        // A box that hasn't all come: given as it comes if it's media, and not before that's known.
        if (parsed_ < have && !ended_ && (have - parsed_ < 8 || !ofMedia(std::string_view(bytes_).substr(static_cast<size_t>(parsed_ - base_) + 4, 4)))) upto = parsed_;
        for (size_t k = init + 1; k < inits_.size(); ++k) {
            const bool whole = k + 1 < inits_.size() || !init_open_;
            if (whole && inits_[k] == inits_[init]) continue;   // (the same again: no other part)
            upto = std::min(upto, inits_at_[k]);
            if (whole && offset >= inits_at_[k]) {
                parts.next = k;
                return 0;
            }
            break;
        }
        if (offset < upto) return give(offset, out, std::min(size, upto - offset));
        if (ended_) return 0;
        cv_.wait_for(lock, std::chrono::milliseconds(100));
    }
}

MediaStream::StreamReader MediaStream::firstPart(std::shared_ptr<const std::atomic<bool>> cancel, std::shared_ptr<Parts> parts) {
    return [this, cancel, parts](int64_t offset, uint8_t* out, int64_t size) { return readPart(0, offset, out, size, *cancel, *parts); };
}

MediaStream::StreamReader MediaStream::nextPart(double seconds, std::shared_ptr<const std::atomic<bool>> cancel, std::shared_ptr<Parts> parts) {
    std::lock_guard<std::mutex> lock(mu_);
    const size_t stopped_at = std::exchange(parts->next, 0);
    if (!stopped_at) return nullptr;
    const Fragment *has = nullptr, *after = nullptr, *there = nullptr;
    for (const Fragment& f : fragments_) {
        if (f.offset < base_) continue;   // let go of
        if (f.start <= seconds + 0.001 && seconds + 0.001 < f.end) has = &f;
        if (f.start > seconds && (!after || f.start <= after->start)) after = &f;
        if (f.init == stopped_at && !there) there = &f;
    }
    // (Asked for the same time again: what has it had no picture there.)
    const Fragment* f = std::exchange(parts->asked, seconds) == seconds ? there : has ? has : after ? after : there;
    if (!f) return nullptr;
    return [this, cancel, parts, from = f->offset, init = f->init, head = inits_[f->init]](int64_t offset, uint8_t* out, int64_t size) -> int64_t {
        const auto before = static_cast<int64_t>(head.size());
        if (offset >= before) return readPart(init, from + (offset - before), out, size, *cancel, *parts);
        const int64_t n = std::min(size, before - offset);
        std::memcpy(out, head.data() + offset, static_cast<size_t>(n));
        return n;
    };
}

bool mediaSourceSupports(std::string_view type) {
    std::string t;
    for (const char c : type) t += static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    const size_t semi = t.find(';');
    std::string container = t.substr(0, semi);
    while (!container.empty() && container.back() == ' ') container.pop_back();
    while (!container.empty() && container.front() == ' ') container.erase(0, 1);
    if (container != "video/mp4" && container != "audio/mp4") return false;
    const size_t codecs = t.find("codecs=", semi == std::string::npos ? t.size() : semi);
    if (codecs == std::string::npos) return true;
    std::string list = t.substr(codecs + 7);
    if (const size_t end = list.find(';'); end != std::string::npos) list.resize(end);
    size_t at = 0, n = 0;
    while (at < list.size()) {
        size_t end = list.find(',', at);
        if (end == std::string::npos) end = list.size();
        std::string c = list.substr(at, end - at);
        at = end + 1;
        std::erase_if(c, [](char ch) { return ch == '"' || ch == '\'' || ch == ' '; });
        if (c.empty()) continue;
        ++n;
        static constexpr std::string_view kKnown[] = {"avc1", "avc3", "mp4a", "opus", "ac-3", "ec-3", "mp3", "flac"};
        bool known = false;
        for (const std::string_view k : kKnown)
            if (c.rfind(k, 0) == 0) known = true;
        if (!known) return false;
    }
    return n > 0;
}

}  // namespace fbx::xweb
