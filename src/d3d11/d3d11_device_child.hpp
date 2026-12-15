#pragma once

#include "Metal.hpp"
#include "d3d11_device.hpp"
#include "com/com_object.hpp"
#include "com/com_private_data.hpp"
#include "d3d11_private.h"

namespace dxmt {

template <typename... Base> class MTLD3D11DeviceObject : public Base... {

public:
  MTLD3D11DeviceObject(MTLD3D11Device *pDevice) : m_parent(pDevice) {}

  virtual void OnSetDebugObjectName(LPCSTR Name) {}

  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize,
                                           void *pData) final {
    return m_privateData.getData(guid, pDataSize, pData);
  }

  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize,
                                           const void *pData) final {
    if (guid == WKPDID_D3DDebugObjectName) {
      auto pool = WMT::MakeAutoreleasePool();
      std::string str((char *)pData, DataSize);
      OnSetDebugObjectName(str.c_str());
    }
    return m_privateData.setData(guid, DataSize, pData);
  }

  HRESULT STDMETHODCALLTYPE
  SetPrivateDataInterface(REFGUID guid, const IUnknown *pUnknown) final {
    return m_privateData.setInterface(guid, pUnknown);
  }

  void STDMETHODCALLTYPE GetDevice(ID3D11Device **ppDevice) final {
    *ppDevice = ref(m_parent);
  }

protected:
  MTLD3D11Device *const m_parent;

private:
  ConcurrentComPrivateData m_privateData;
};

/**
A DeviceChild holds a strong reference to the Device while its public
reference count is above 0, so the Device outlives every child an application
still has.

Whatever the Device owns (the immediate context and its state, command lists
and the chunks that run them) must therefore hold its DeviceChild by a private
reference, `Com<T, false>`: a public one would keep the Device alive forever.
*/

template <typename... Base>
class MTLD3D11DeviceChild : public MTLD3D11DeviceObject<ComObject<Base...>> {

public:
  MTLD3D11DeviceChild(MTLD3D11Device *pDevice)
      : MTLD3D11DeviceObject<ComObject<Base...>>(pDevice) {}

  virtual ~MTLD3D11DeviceChild() {};

  ULONG STDMETHODCALLTYPE AddRef() {
    uint32_t refCount = this->m_refCount++;
    if (unlikely(!refCount)) {
      this->m_parent->AddRef();
      this->AddRefPrivate();
    }
    return refCount + 1;
  }

  ULONG STDMETHODCALLTYPE Release() {
    // The last private reference deletes this object, whose destructor still uses the device.
    MTLD3D11Device *parent = this->m_parent;
    uint32_t refCount = --this->m_refCount;
    if (unlikely(!refCount)) {
      this->ReleasePrivate();
      parent->Release();
    }
    return refCount;
  }
};

/**
Object lifetime is maintained separately
So `AddRef`/`Release` only maintains a refcount that makes
the application happy. That means 0 refcount is still valid
and won't cause object destruction.
 */
template <typename... Base>
class ManagedDeviceChild : public MTLD3D11DeviceObject<Base...> {

public:
  ManagedDeviceChild(MTLD3D11Device *pDevice)
      : MTLD3D11DeviceObject<Base...>(pDevice) {}

  virtual ~ManagedDeviceChild() {};

  ULONG STDMETHODCALLTYPE AddRef() {
    uint32_t refCount = this->m_refCount++;
    if (unlikely(!refCount)) {
      this->m_parent->AddRef();
      this->AddRefPrivate();
    }
    return refCount + 1;
  }

  ULONG STDMETHODCALLTYPE Release() {
    D3D11_ASSERT(m_refCount > 0u && "try to release a 0 reference object");
    uint32_t refCount = --this->m_refCount;
    if (unlikely(!refCount)) {
      this->ReleasePrivate();
      this->m_parent->Release();
    }
    return refCount;
  }

  virtual void Recycle() {}

  void AddRefPrivate() { ++m_refPrivate; }

  void ReleasePrivate() {
    D3D11_ASSERT(m_refPrivate > 0u && "try to release a 0 reference object");
    uint32_t refPrivate = --m_refPrivate;
    if (unlikely(!refPrivate)) {
      this->Recycle();
    }
  }

protected:
  std::atomic<uint32_t> m_refCount = {0ul};
  std::atomic<uint32_t> m_refPrivate = {0ul};
};

} // namespace dxmt
