#pragma once

#include "util_svector.hpp"
#include <algorithm>
#include <atomic>
#include <memory>
#include <vector>

namespace dxmt {

// Grows under its owner's lock and is read without one. What a reader can still hold is kept: elements don't move, and
// a table that was outgrown lives as long as the list.
template <typename Ref, uint32_t Inline> class published_list {
  using T = std::remove_reference_t<decltype(*std::declval<Ref &>())>;

public:
  published_list() = default;
  published_list(const published_list &) = delete;
  published_list &operator=(const published_list &) = delete;

  // Null for an element not published yet.
  T *
  find(uint32_t index) const {
    if (index >= count_.load(std::memory_order_acquire))
      return nullptr;
    return table_.load(std::memory_order_acquire)[index];
  }

  uint32_t
  size() const {
    return count_.load(std::memory_order_acquire);
  }

  void
  push_back(Ref &&element) {
    const uint32_t count = count_.load(std::memory_order_relaxed);
    if (count == capacity_) {
      auto grown = std::make_unique<T *[]>(capacity_ * 2);
      std::copy_n(table_.load(std::memory_order_relaxed), count, grown.get());
      table_.store(grown.get(), std::memory_order_release);
      tables_.push_back(std::move(grown));
      capacity_ *= 2;
    }
    table_.load(std::memory_order_relaxed)[count] = &*element;
    elements_.push_back(std::move(element));
    count_.store(count + 1, std::memory_order_release);
  }

private:
  std::atomic<uint32_t> count_ = 0;
  uint32_t capacity_ = Inline;
  T *inline_[Inline] = {};
  std::atomic<T **> table_ = inline_;
  std::vector<std::unique_ptr<T *[]>> tables_;
  small_vector<Ref, Inline> elements_;
};

} // namespace dxmt
