#pragma once

#include "dxmt_buffer.hpp"
#include <iterator>
#include <map>
#include <utility>

namespace dxmt {

// The buffers by GPU address. Those placed on one heap may overlap, so each entry also names the buffer that reaches
// furthest of it and all that start before it: when any of them holds an address past its start, that one does.
class BufferAddressMap {
public:
  void
  insert(BufferAllocation *allocation) {
    auto it = furthest_.emplace(Key(allocation->gpuAddress(), allocation), allocation).first;
    it->second = furthestAt(it);
    for (++it; it != furthest_.end() && end(it->second) < end(allocation); ++it)
      it->second = allocation;
  }

  void
  remove(BufferAllocation *allocation) {
    auto it = furthest_.find(Key(allocation->gpuAddress(), allocation));
    if (it == furthest_.end())
      return;
    for (it = furthest_.erase(it); it != furthest_.end() && it->second == allocation; ++it)
      it->second = furthestAt(it);
  }

  // Of the buffers that hold `address`, the one with the most bytes after it.
  BufferAllocation *
  find(uint64_t address) const {
    auto it = furthest_.lower_bound(Key(address + 1, nullptr));
    if (it == furthest_.begin())
      return nullptr;
    auto allocation = std::prev(it)->second;
    return address < end(allocation) ? allocation : nullptr;
  }

private:
  using Key = std::pair<uint64_t, BufferAllocation *>;
  using Map = std::map<Key, BufferAllocation *>;

  static uint64_t
  end(const BufferAllocation *allocation) {
    return allocation->gpuAddress() + allocation->length();
  }

  BufferAllocation *
  furthestAt(Map::iterator it) {
    auto own = it->first.second;
    if (it == furthest_.begin())
      return own;
    auto before = std::prev(it)->second;
    return end(before) < end(own) ? own : before;
  }

  Map furthest_;
};

} // namespace dxmt
