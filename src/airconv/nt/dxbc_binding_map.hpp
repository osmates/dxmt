#pragma once

#include "air_builder.hpp"
#include "llvm/IR/Value.h"

namespace dxmt::dxbc {

struct ConstantBufferDescriptor {
  llvm::Value *Pointer;
  llvm::Value *Metadata; // may be null
};

// A table CBV's Metadata is its SizeInBytes in the low 32 bits and its whole 16-byte rows in the high 32, both set
// when the view is made. A root CBV and a Direct3D 11 constant buffer have none and are not bounded: these give null.
inline llvm::Value *
ConstantBufferRowWithin(llvm::IRBuilderBase &B, const ConstantBufferDescriptor &CB, llvm::Value *Row) {
  if (!CB.Metadata)
    return nullptr;
  return B.CreateICmpULT(Row, B.CreateZExtOrTrunc(B.CreateLShr(CB.Metadata, 32), Row->getType()));
}

inline llvm::Value *
ConstantBufferBytesWithin(
    llvm::IRBuilderBase &B, const ConstantBufferDescriptor &CB, llvm::Value *ByteOffset, uint32_t Bytes
) {
  if (!CB.Metadata)
    return nullptr;
  auto *Size = B.CreateTrunc(CB.Metadata, B.getInt32Ty());
  auto *Limit = B.CreateSelect(
      B.CreateICmpUGE(Size, B.getInt32(Bytes)), B.CreateAdd(B.CreateSub(Size, B.getInt32(Bytes)), B.getInt32(1)),
      B.getInt32(0)
  );
  return B.CreateICmpULT(ByteOffset, B.CreateZExtOrTrunc(Limit, ByteOffset->getType()));
}

// A read outside the view loads at index 0 and gives 0. Selecting the index and the value costs Metal less than
// selecting the pointer.
inline llvm::Value *
ConstantBufferIndex(llvm::IRBuilderBase &B, llvm::Value *Within, llvm::Value *Index) {
  if (!Within)
    return Index;
  return B.CreateSelect(Within, Index, llvm::Constant::getNullValue(Index->getType()));
}

inline llvm::Value *
ConstantBufferValue(llvm::IRBuilderBase &B, llvm::Value *Within, llvm::Value *Value) {
  if (!Within)
    return Value;
  return B.CreateSelect(Within, Value, llvm::Constant::getNullValue(Value->getType()));
}

struct SamplerDescriptor {
  llvm::Value *SamplerHandle;
  llvm::Value *CubeSamplerHandle;
  llvm::Value *Metadata;
};

struct TextureDescirptor {
  llvm::Value *ResourceHandle;
  llvm::Value *Metadata;
  bool GlobalCoherent;
  llvm::air::Texture::ResourceKind ResourceKind;
  llvm::air::Texture::ResourceKind ResourceKindLogical;
  llvm::air::Texture::MemoryAccess MemoryAccess;
  llvm::air::Texture::SampleType SampleType;

};

struct BufferDescriptor {
  llvm::Value *Pointer;
  llvm::Value *Metadata;
  uint32_t StructureStride;
  bool GlobalCoherent;
};

struct CounterDescriptor {
  llvm::Value *Pointer;
};

// Adds Amount to a UAV's counter and gives the count before, or after for a negative Amount. A view without a counter,
// the device's or a null descriptor, has a null pointer: nothing is updated and the count is 0. Null for a pointer
// that is not to a device i32.
inline llvm::Value *
UpdateCounter(llvm::air::AIRBuilder &AIR, llvm::Function *Function, llvm::Value *Pointer, int32_t Amount) {
  auto &B = AIR.builder;
  auto *Ty = llvm::dyn_cast<llvm::PointerType>(Pointer->getType());
  if (!Ty || Ty->getAddressSpace() != 1 || Ty->getNonOpaquePointerElementType() != B.getInt32Ty())
    return nullptr;
  auto *Before = B.GetInsertBlock();
  auto *Update = llvm::BasicBlock::Create(B.getContext(), "counter", Function);
  auto *After = llvm::BasicBlock::Create(B.getContext(), "counter_end", Function);
  B.CreateCondBr(B.CreateIsNotNull(Pointer), Update, After);
  B.SetInsertPoint(Update);
  llvm::Value *Count = Amount < 0
                           ? AIR.CreateAtomicRMW(llvm::AtomicRMWInst::Sub, Pointer, B.getInt32(-(int64_t)Amount))
                           : AIR.CreateAtomicRMW(llvm::AtomicRMWInst::Add, Pointer, B.getInt32(Amount));
  if (Amount < 0)
    Count = B.CreateAdd(Count, B.getInt32(Amount));
  auto *UpdateEnd = B.GetInsertBlock();
  B.CreateBr(After);
  B.SetInsertPoint(After);
  auto *Phi = B.CreatePHI(B.getInt32Ty(), 2);
  Phi->addIncoming(Count, UpdateEnd);
  Phi->addIncoming(B.getInt32(0), Before);
  return Phi;
}

using RangeId = uint32_t;

class BindingMap {
public:
  virtual ~BindingMap() {};
  virtual llvm::Optional<ConstantBufferDescriptor>
  GetConstantBuffer(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
  virtual llvm::Optional<SamplerDescriptor>
  GetSampler(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
  virtual llvm::Optional<TextureDescirptor>
  GetSRVTexture(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
  virtual llvm::Optional<TextureDescirptor>
  GetUAVTexture(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
  virtual llvm::Optional<BufferDescriptor>
  GetSRVBuffer(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
  virtual llvm::Optional<BufferDescriptor>
  GetUAVBuffer(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
  virtual llvm::Optional<CounterDescriptor>
  GetUAVCounter(llvm::air::AIRBuilder &Builder, RangeId Range, llvm::Value *Index) = 0;
};

} // namespace dxmt::dxbc