#pragma once
#include "d3d11_4.h"
#include <atomic>

namespace dxmt {

// Recursive, and always taken: an app may share a context between threads
// without asking for protection.
class d3d11_device_mutex {
public:
  void lock();
  void unlock() noexcept;

  // For the last owner of what it guards, whose thread an Enter may have kept it.
  void abandon() noexcept;

  // Only what the app asked for, and reads back.
  std::atomic_bool protection_asked = false;

private:
  std::atomic_uint32_t owner_ = 0;
  // Only the owner touches it.
  uint32_t counter_ = 0;
};

class D3D11Multithread : public ID3D11Multithread {
public:
  D3D11Multithread(IUnknown *container, d3d11_device_mutex &mutex)
      : container_(container), mutex_(mutex) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    return container_->QueryInterface(riid, ppvObject);
  }

  ULONG STDMETHODCALLTYPE AddRef() final { return container_->AddRef(); }

  ULONG STDMETHODCALLTYPE Release() final { return container_->Release(); }

  void STDMETHODCALLTYPE Enter() final { mutex_.lock(); }

  void STDMETHODCALLTYPE Leave() final { mutex_.unlock(); }

  WINBOOL STDMETHODCALLTYPE SetMultithreadProtected(WINBOOL Enable) final {
    return mutex_.protection_asked.exchange(Enable);
  }

  WINBOOL STDMETHODCALLTYPE GetMultithreadProtected() final {
    return mutex_.protection_asked.load();
  }

private:
  IUnknown *container_;
  d3d11_device_mutex &mutex_;
};

} // namespace dxmt
