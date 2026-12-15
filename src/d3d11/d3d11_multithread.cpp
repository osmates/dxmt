#include "d3d11_multithread.hpp"
#include "thread.hpp"
#include <atomic>

namespace dxmt {

// Waits with atomic wait, which spins briefly and then sleeps, so a thread
// kept out by a long Enter does not burn its core.
void d3d11_device_mutex::lock() {
  if (!protected_.load(std::memory_order_acquire))
    return;
  const uint32_t tid = dxmt::this_thread::get_id();
  if (owner_.load(std::memory_order_relaxed) == tid) {
    counter_++;
    return;
  }
  for (;;) {
    uint32_t owner = 0;
    if (owner_.compare_exchange_weak(owner, tid, std::memory_order_acquire))
      break;
    if (owner)
      owner_.wait(owner, std::memory_order_relaxed);
    if (!protected_.load(std::memory_order_acquire))
      return;
  }
  counter_ = 1;
}

// A Leave without this thread's Enter, or after protection was turned off,
// is ignored.
void d3d11_device_mutex::unlock() noexcept {
  if (owner_.load(std::memory_order_relaxed) != dxmt::this_thread::get_id())
    return;
  if (--counter_ == 0) {
    owner_.store(0, std::memory_order_release);
    owner_.notify_one();
  }
}

bool d3d11_device_mutex::set_protected(bool Protected) {
  bool ret = protected_.exchange(Protected, std::memory_order_acq_rel);
  if (ret && !Protected) {
    owner_.store(0, std::memory_order_release);
    owner_.notify_all();
  }
  return ret;
}
bool d3d11_device_mutex::get_protected() {
  return protected_.load(std::memory_order_acquire);
}

}; // namespace dxmt