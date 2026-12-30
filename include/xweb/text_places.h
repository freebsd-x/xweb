#pragma once

// Between a text node and how it's drawn: its spaces collapse, a line's last ones go, a soft
// hyphen or a zero width space isn't seen, letters may be capitals (a..z only, see layout's transformed()), and an
// ellipsis or a hyphen is drawn that isn't in it.

#include <cstddef>
#include <string_view>
#include <utility>
#include <vector>

namespace fbx::xweb {

// Calls `f(run, byte, from, to)` for each character of the runs drawn (in order) that's one of
// `data`'s, [from, to) there; or with from == to for one that isn't. Stops when it says false.
template <typename F>
void alignText(std::string_view data, const std::vector<std::string_view>& runs, F&& f) {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; };
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
    // A character that's never drawn begins there: its bytes.
    const auto unseen = [&](size_t at) -> size_t {
        return data.substr(at, 2) == "\xC2\xAD" ? 2 : data.substr(at, 3) == "\xE2\x80\x8B" ? 3 : 0;
    };
    size_t pos = 0;
    for (size_t r = 0; r < runs.size(); ++r) {
        const std::string_view run = runs[r];
        for (size_t j = 0, len = 1; j < run.size(); j += len) {
            len = 1;
            while (j + len < run.size() && (static_cast<unsigned char>(run[j + len]) & 0xC0) == 0x80) ++len;
            size_t at = pos;
            bool found;
            if (space(run[j])) {
                while (at < data.size() && unseen(at)) at += unseen(at);
                found = at < data.size() && space(data[at]);
            } else {
                while (at < data.size() && (space(data[at]) || unseen(at)) && data.substr(at, len) != run.substr(j, len))
                    at += space(data[at]) ? 1 : unseen(at);
                found = data.size() - at >= len && (len == 1 ? lower(data[at]) == lower(run[j]) : data.substr(at, len) == run.substr(j, len));
            }
            if (!f(r, j, found ? at : pos, found ? at + len : pos)) return;
            if (found) pos = at + len;
        }
    }
}

// Where in `data` a place in what's drawn is: before the character at `byte` of `run`, or after
// the run's last.
[[nodiscard]] inline size_t placeInData(std::string_view data, const std::vector<std::string_view>& runs, size_t run, size_t byte) {
    size_t out = 0;
    alignText(data, runs, [&](size_t r, size_t j, size_t from, size_t to) {
        if (r > run) return false;
        if (r == run && j >= byte) return out = from, false;
        out = to;
        return true;
    });
    return out;
}

// And the other way, (run, byte): for what begins at `at`, the first character drawn from there
// on; for what `ends` there, the end of the last one before it. The nearest, if there's none.
[[nodiscard]] inline std::pair<size_t, size_t> placeInRuns(std::string_view data, const std::vector<std::string_view>& runs, size_t at, bool ends) {
    std::pair<size_t, size_t> before{0, 0}, after = runs.empty() ? before : std::pair{runs.size() - 1, runs.back().size()};
    alignText(data, runs, [&](size_t r, size_t j, size_t from, size_t to) {
        if (from == to) return true;
        if (from >= at) return after = {r, j}, false;
        size_t len = 1;
        while (j + len < runs[r].size() && (static_cast<unsigned char>(runs[r][j + len]) & 0xC0) == 0x80) ++len;
        before = {r, j + len};
        return true;
    });
    return ends ? before : after;
}

}  // namespace fbx::xweb
