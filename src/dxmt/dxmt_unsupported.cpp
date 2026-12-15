#include "dxmt_unsupported.hpp"
#include "log/log.hpp"
#include <atomic>

namespace dxmt {

static std::atomic<uint64_t> calls[(uint32_t)UnsupportedCall::Any + 1];

void
RefuseUnsupported(UnsupportedCall Kind, const char *pCall) {
  calls[(uint32_t)UnsupportedCall::Any].fetch_add(1, std::memory_order_relaxed);
  if (calls[(uint32_t)Kind].fetch_add(1, std::memory_order_relaxed) == 0)
    Logger::err(str::format(pCall, " is not supported and left out; more calls of its kind are only counted"));
}

uint64_t
UnsupportedCalls(UnsupportedCall Kind) {
  if (Kind < UnsupportedCall::Bundle || Kind > UnsupportedCall::Any)
    return 0;
  return calls[(uint32_t)Kind].load(std::memory_order_relaxed);
}

} // namespace dxmt
