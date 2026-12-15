#pragma once
#include "llvm/IR/PassManager.h"

namespace llvm::air {
// Gives 0 for each part of a gather's offset that is undef or poison once the program is optimized: Metal's compiler
// crashes on such a gather, and DXIL leaves the offset a gather takes none of undef.
class DefinedGatherOffsetPass : public PassInfoMixin<DefinedGatherOffsetPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};
} // namespace llvm::air
