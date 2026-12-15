#include "d3d11_multithread.hpp"
#include "thread.hpp"

namespace dxmt {

// Waits with atomic wait, which spins briefly and then sleeps, so a thread
// kept out by a long Enter does not burn its core.
void d3d11_device_mutex::lock() {
  const uint32_t tid = dxmt::this_thread::get_id();
  if (owner_.load(std::memory_order_relaxed) == tid) {
    counter_++;
    return;
  }
  uint32_t owner = 0;
  while (!owner_.compare_exchange_weak(owner, tid, std::memory_order_acquire, std::memory_order_relaxed)) {
    if (owner)
      owner_.wait(owner, std::memory_order_relaxed);
    owner = 0;
  }
  counter_ = 1;
}

// A Leave without this thread's Enter is ignored.
void d3d11_device_mutex::unlock() noexcept {
  if (owner_.load(std::memory_order_relaxed) != dxmt::this_thread::get_id())
    return;
  if (--counter_ == 0) {
    owner_.store(0, std::memory_order_release);
    owner_.notify_one();
  }
}

void d3d11_device_mutex::abandon() noexcept {
  counter_ = 0;
  owner_.store(0, std::memory_order_relaxed);
}

}; // namespace dxmt
