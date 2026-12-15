#include "gather_offset.hpp"
#include "llvm/Analysis/VectorUtils.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"

namespace llvm::air {

PreservedAnalyses
DefinedGatherOffsetPass::run(Function &F, FunctionAnalysisManager &AM) {
  bool Changed = false;
  for (auto &BB : F) {
    for (auto &Inst : BB) {
      auto *Call = dyn_cast<CallInst>(&Inst);
      if (!Call || !Call->getCalledFunction() || !Call->getCalledFunction()->getName().startswith("air.gather_"))
        continue;
      for (auto &Use : Call->args()) {
        // The offset is the one int2 operand of a gather.
        auto *Type = dyn_cast<FixedVectorType>(Use->getType());
        if (!Type || !Type->getElementType()->isIntegerTy(32) || Type->getNumElements() != 2)
          continue;
        SmallVector<Value *, 2> Parts;
        bool Undef = false;
        for (unsigned I = 0; I < 2; I++) {
          auto *Part = findScalarElement(Use.get(), I);
          Undef |= Part && isa<UndefValue>(Part);
          Parts.push_back(Part);
        }
        if (!Undef)
          continue;
        IRBuilder<> Builder(Call);
        Value *Offset = Constant::getNullValue(Type);
        for (unsigned I = 0; I < 2; I++) {
          auto *Part = Parts[I] ? Parts[I] : Builder.CreateExtractElement(Use.get(), I);
          if (!isa<UndefValue>(Part))
            Offset = Builder.CreateInsertElement(Offset, Part, I);
        }
        Use.set(Offset);
        Changed = true;
      }
    }
  }
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace llvm::air
