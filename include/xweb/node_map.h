// SPDX-License-Identifier: MIT
#pragma once

// A map by node, for what's looked up for each element again and again (its style, at
// every layout, and in printing it): open addressing in one array, no allocation per entry,
// and a power of two in size, so finding one is a multiply and a mask, not a division.
// As std::unordered_map, but what's in it moves when it grows: hold no reference to a value
// across an insertion.

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>
#include <vector>

namespace fbx::xweb {

class Node;

template <class V>
class NodeMap {
public:
    using key_type = const Node*;
    using value_type = std::pair<const Node*, V>;

    template <bool Const>
    class Iter {
    public:
        using Slots = std::conditional_t<Const, const std::vector<value_type>, std::vector<value_type>>;
        using Ref = std::conditional_t<Const, const value_type&, value_type&>;
        using Ptr = std::conditional_t<Const, const value_type*, value_type*>;
        Iter() = default;
        Iter(Slots* s, size_t i) : s_(s), i_(i) { skip(); }
        operator Iter<true>() const { return Iter<true>(s_, i_); }   // NOLINT: as std's
        Ref operator*() const { return (*s_)[i_]; }
        Ptr operator->() const { return &(*s_)[i_]; }
        Iter& operator++() {
            ++i_;
            skip();
            return *this;
        }
        bool operator==(const Iter& o) const { return i_ == o.i_; }
        bool operator!=(const Iter& o) const { return i_ != o.i_; }

    private:
        void skip() {
            while (s_ && i_ < s_->size() && !live((*s_)[i_].first)) ++i_;
        }
        Slots* s_ = nullptr;
        size_t i_ = 0;
    };
    using iterator = Iter<false>;
    using const_iterator = Iter<true>;

    iterator begin() { return {&slots_, 0}; }
    iterator end() { return {&slots_, slots_.size()}; }
    const_iterator begin() const { return {&slots_, 0}; }
    const_iterator end() const { return {&slots_, slots_.size()}; }

    [[nodiscard]] size_t size() const { return size_; }
    [[nodiscard]] bool empty() const { return size_ == 0; }

    void clear() {
        slots_.clear();
        size_ = used_ = 0;
    }

    void reserve(size_t n) {
        if ((n + 1) * 4 > slots_.size() * 3) grow(n);
    }

    iterator find(const Node* k) {
        const size_t i = at(k);
        return {&slots_, i == kNone ? slots_.size() : i};
    }
    const_iterator find(const Node* k) const {
        const size_t i = at(k);
        return {&slots_, i == kNone ? slots_.size() : i};
    }
    [[nodiscard]] size_t count(const Node* k) const { return at(k) != kNone; }

    V& operator[](const Node* k) {
        if (const size_t i = at(k); i != kNone) return slots_[i].second;
        if ((used_ + 1) * 4 > slots_.size() * 3) grow(size_ + 1);
        const size_t mask = slots_.size() - 1;
        for (size_t i = hash(k) & mask;; i = (i + 1) & mask) {
            const Node* s = slots_[i].first;
            if (s == nullptr || s == tomb()) {
                if (s == nullptr) ++used_;
                slots_[i] = {k, V{}};
                ++size_;
                return slots_[i].second;
            }
        }
    }

    template <class... A>
    std::pair<iterator, bool> emplace(const Node* k, A&&... a) {
        if (const size_t i = at(k); i != kNone) return {iterator(&slots_, i), false};
        V& v = (*this)[k];
        v = V(std::forward<A>(a)...);
        return {find(k), true};
    }

    size_t erase(const Node* k) {
        const size_t i = at(k);
        if (i == kNone) return 0;
        slots_[i] = {tomb(), V{}};
        --size_;
        return 1;
    }

private:
    static constexpr size_t kNone = ~size_t{0};
    static const Node* tomb() { return reinterpret_cast<const Node*>(uintptr_t{1}); }
    static bool live(const Node* k) { return k != nullptr && k != tomb(); }
    static size_t hash(const Node* k) {
        uint64_t h = (reinterpret_cast<uintptr_t>(k) >> 3) * 0x9E3779B97F4A7C15ull;
        return static_cast<size_t>(h ^ (h >> 32));
    }

    size_t at(const Node* k) const {
        if (slots_.empty() || !live(k)) return kNone;
        const size_t mask = slots_.size() - 1;
        for (size_t i = hash(k) & mask;; i = (i + 1) & mask) {
            const Node* s = slots_[i].first;
            if (s == k) return i;
            if (s == nullptr) return kNone;
        }
    }

    void grow(size_t want) {
        size_t cap = 16;
        while (cap * 3 < (want + 1) * 4 * 2) cap *= 2;   // (room to spare: half full at most)
        std::vector<value_type> old;
        old.swap(slots_);
        slots_.assign(cap, value_type{nullptr, V{}});
        size_ = used_ = 0;
        for (value_type& e : old)
            if (live(e.first)) (*this)[e.first] = std::move(e.second);
    }

    std::vector<value_type> slots_;
    size_t size_ = 0;   // live entries
    size_t used_ = 0;   // live and erased: how full the probes are
};

}  // namespace fbx::xweb
