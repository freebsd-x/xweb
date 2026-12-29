#pragma once

// The ordered store of bytes IndexedDB is made on (script_idb.h says what's asked of it), in
// memory: for a page with nowhere to keep anything (a file, a frame of another site, a test).
// The browser's own is kept in a file (xfetch's site_database.h) and answers just the same.
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "shared/idb_locks.h"

namespace fbx::xweb {

class IdbMemory {
public:
    static constexpr size_t kMaxBytes = 256u << 20;     // all of it together
    static constexpr size_t kReplyBytes = 8u << 20;     // about the most a range gives at once ("more")

    // The answer, or nothing if it isn't a request (or there's no more room).
    std::optional<std::string> ask(std::string_view in) {
        In r{in};
        std::string out;
        switch (r.byte()) {
            case 'R': {
                const std::string space = r.str(), lo = r.str(), hi = r.str();
                const uint8_t flags = r.byte();
                const uint32_t limit = r.num();
                if (!r.done()) return std::nullopt;
                uint32_t n = 0;
                bool more = false;
                std::string list;
                const auto take = [&](const std::string& k, const std::string& v) {
                    if ((limit && n >= limit) || list.size() > kReplyBytes) return !(more = true);
                    str(list, k);
                    str(list, flags & 2 ? std::string_view{} : std::string_view(v));
                    ++n;
                    return true;
                };
                if (const auto s = spaces_.find(space); s != spaces_.end() && (hi.empty() || lo < hi)) {
                    const auto from = s->second.lower_bound(lo), to = hi.empty() ? s->second.end() : s->second.lower_bound(hi);
                    if (flags & 1) {
                        for (auto it = to; it != from;)
                            if (--it; !take(it->first, it->second)) break;
                    } else {
                        for (auto it = from; it != to && take(it->first, it->second); ++it) {}
                    }
                }
                out += static_cast<char>(more);
                num(out, n);
                return out + list;
            }
            case 'M': {
                const std::string space = r.str();
                const auto s = spaces_.find(space);
                for (uint32_t n = r.num(); n-- && !r.bad;) {
                    const std::string k = r.str();
                    const std::string* v = nullptr;
                    if (s != spaces_.end())
                        if (const auto it = s->second.find(k); it != s->second.end()) v = &it->second;
                    out += static_cast<char>(v != nullptr);
                    if (v) str(out, *v);
                }
                return r.done() ? std::optional(out) : std::nullopt;
            }
            case 'L': {
                const std::string token = r.str(), database = r.str();
                const uint8_t mode = r.byte();
                std::vector<std::string> scope;
                for (uint32_t n = r.num(); n-- && !r.bad;) scope.push_back(r.str());
                const std::string space = r.str(), key = r.str();
                if (!r.done() || mode > 2) return std::nullopt;
                if (!locks_.ask(token, database, static_cast<shared::IdbLocks::Mode>(mode), std::move(scope))) return std::string(1, '\0');
                std::string one = "M";
                str(one, space);
                num(one, 1);
                str(one, key);
                return "\1" + *ask(one);
            }
            case 'U': {
                const std::string token = r.str();
                if (!r.done()) return std::nullopt;
                locks_.done(token);
                return out;
            }
            case 'N': {
                const std::string space = r.str(), lo = r.str(), hi = r.str();
                if (!r.done()) return std::nullopt;
                uint32_t n = 0;
                if (const auto s = spaces_.find(space); s != spaces_.end() && (hi.empty() || lo < hi))
                    n = static_cast<uint32_t>(std::distance(s->second.lower_bound(lo), hi.empty() ? s->second.end() : s->second.lower_bound(hi)));
                num(out, n);
                return out;
            }
            case 'W': {
                // Read through first: all of it, or none.
                In look = r;
                size_t more = 0;
                for (uint32_t n = look.num(); n-- && !look.bad;) {
                    const uint8_t op = look.byte();
                    more += look.str().size();
                    if (op == 'S' || op == 'D') more += look.str().size();
                    if (op == 'S') more += look.str().size();
                    if (op != 'S' && op != 'D' && op != 'X' && op != 'P') look.bad = true;
                }
                if (!look.done() || bytes_ + more > kMaxBytes) return std::nullopt;
                for (uint32_t n = r.num(); n--;) {
                    const uint8_t op = r.byte();
                    const std::string space = r.str();
                    if (op == 'P') {
                        for (auto it = spaces_.lower_bound(space); it != spaces_.end() && it->first.starts_with(space);) it = drop(it);
                        continue;
                    }
                    if (op == 'X') {
                        if (const auto it = spaces_.find(space); it != spaces_.end()) drop(it);
                        continue;
                    }
                    const std::string key = r.str();
                    auto& s = spaces_[space];
                    if (const auto it = s.find(key); it != s.end()) {
                        bytes_ -= it->first.size() + it->second.size();
                        s.erase(it);
                    }
                    if (op == 'S') {
                        std::string v = r.str();
                        bytes_ += key.size() + v.size();
                        s.emplace(key, std::move(v));
                    }
                }
                return out;
            }
        }
        return std::nullopt;
    }

private:
    using Space = std::map<std::string, std::string>;   // (std::string compares as unsigned bytes)
    struct In {
        std::string_view in;
        bool bad = false;
        uint8_t byte() {
            if (in.empty()) { bad = true; return 0; }
            const auto b = static_cast<uint8_t>(in.front());
            in.remove_prefix(1);
            return b;
        }
        uint32_t num() {
            uint32_t v = 0;
            for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(byte()) << (8 * i);
            return v;
        }
        std::string str() {
            const uint32_t n = num();
            if (bad || n > in.size()) { bad = true; return {}; }
            std::string s(in.substr(0, n));
            in.remove_prefix(n);
            return s;
        }
        bool done() const { return !bad && in.empty(); }
    };
    static void num(std::string& out, uint32_t v) { for (int i = 0; i < 4; ++i) out += static_cast<char>((v >> (8 * i)) & 0xFF); }
    static void str(std::string& out, std::string_view s) { num(out, static_cast<uint32_t>(s.size())); out += s; }
    std::map<std::string, Space>::iterator drop(std::map<std::string, Space>::iterator it) {
        for (const auto& [k, v] : it->second) bytes_ -= k.size() + v.size();
        return spaces_.erase(it);
    }
    std::map<std::string, Space> spaces_;
    size_t bytes_ = 0;
    shared::IdbLocks locks_;
};

}  // namespace fbx::xweb
