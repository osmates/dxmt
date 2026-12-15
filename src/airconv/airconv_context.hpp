#pragma once
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"
#include "llvm/Passes/OptimizationLevel.h"

namespace dxmt {

void initializeModule(llvm::Module &M);

void runOptimizationPasses(llvm::Module &M);

// Fails when a converter made invalid IR, as a crafted program can make it do, before the passes or Metal see it.
llvm::Error verifyConvertedModule(llvm::Module &M);

void linkMSAD(llvm::Module &M);

void linkSamplePos(llvm::Module &M);

void linkTessellation(llvm::Module &M);

} // namespace dxmt