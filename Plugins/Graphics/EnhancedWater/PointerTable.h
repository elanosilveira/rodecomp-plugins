// A map keyed by address, for lookups made for every draw: open addressing over a flat array (no node allocated per
// key, no bucket list walked), the values kept in insertion order. Clearing keeps the storage, so a table filled again
// each frame allocates nothing once it has grown.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace enhanced {
  template <class Value>
  class PointerTable {
  public:
    // The value for `key`, value-initialised when it was absent.
    Value& operator[](const void* key) {
      if ((entries_.size() + 1) * 2 > slots_.size()) Grow();
      const std::size_t mask = slots_.size() - 1;
      for (std::size_t i = Hash(key) & mask;; i = (i + 1) & mask) {
        if (slots_[i] == 0) {
          entries_.emplace_back(key, Value{});
          slots_[i] = static_cast<std::uint32_t>(entries_.size());
          return entries_.back().second;
        }
        auto& entry = entries_[slots_[i] - 1];
        if (entry.first == key) return entry.second;
      }
    }

    // Null when absent.
    const Value* Find(const void* key) const {
      if (entries_.empty()) return nullptr;
      const std::size_t mask = slots_.size() - 1;
      for (std::size_t i = Hash(key) & mask;; i = (i + 1) & mask) {
        if (slots_[i] == 0) return nullptr;
        const auto& entry = entries_[slots_[i] - 1];
        if (entry.first == key) return &entry.second;
      }
    }

    bool empty() const { return entries_.empty(); }

    void clear() {
      if (entries_.empty()) return;
      std::fill(slots_.begin(), slots_.end(), 0u);
      entries_.clear();
    }

    void swap(PointerTable& other) noexcept {
      entries_.swap(other.entries_);
      slots_.swap(other.slots_);
    }

  private:
    static std::size_t Hash(const void* key) {
      // Objects are at least 4-byte aligned; mix the address so neighbours spread over the table.
      std::uint32_t x = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(key));
      x ^= x >> 16;
      x *= 0x7FEB352Du;
      x ^= x >> 15;
      x *= 0x846CA68Bu;
      x ^= x >> 16;
      return x;
    }

    // Twice the slots (at least 64), the entries placed again.
    void Grow() {
      slots_.assign(std::max<std::size_t>(64, slots_.size() * 2), 0u);
      const std::size_t mask = slots_.size() - 1;
      for (std::size_t e = 0; e < entries_.size(); ++e) {
        std::size_t i = Hash(entries_[e].first) & mask;
        while (slots_[i] != 0) i = (i + 1) & mask;
        slots_[i] = static_cast<std::uint32_t>(e + 1);
      }
    }

    std::vector<std::pair<const void*, Value>> entries_;
    std::vector<std::uint32_t> slots_;  // an entry's index + 1; 0: empty
  };
}
