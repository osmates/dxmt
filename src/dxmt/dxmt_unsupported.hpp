#pragma once

#include <cstdint>

namespace dxmt {

// enum dxmt_unsupported_call in dxmt_native.h, in the same order.
enum class UnsupportedCall : uint32_t {
  Bundle = 1,
  Predication,
  Tiles,
  AtomicCopy,
  ViewInstancing,
  SamplePositions,
  Resolve,
  RenderTargetView,
  Copy,
  MapDefault,
  NestedCommandList,
  SwapChain,
  Surface,
  Any,
};

// Counts a call that is left undone, and logs the first of each kind.
void RefuseUnsupported(UnsupportedCall Kind, const char *pCall);

uint64_t UnsupportedCalls(UnsupportedCall Kind);

} // namespace dxmt
