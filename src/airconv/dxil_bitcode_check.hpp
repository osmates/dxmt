#pragma once

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

namespace dxmt::dxil {

// Refuses bitcode that LLVM 15's reader would take as it is and that no DXIL program has.
llvm::Error check_bitcode(llvm::StringRef bitcode);

} // namespace dxmt::dxil
