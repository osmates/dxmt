// dxil_assemble --dis <container>: the DXIL program's LLVM IR, on stdout.
// dxil_assemble <in.ll> <container> <out>: in.ll as the DXIL part, alone, of a
// new container, with the program and DXIL versions of the given container's.
// Builds against DXMT's LLVM: the crafted programs the tests feed the
// converter are written by hand from a compiled one.
#include "llvm/AsmParser/Parser.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"

#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

static std::vector<char> read(const char *path) {
  std::ifstream f(path, std::ios::binary);
  return std::vector<char>(std::istreambuf_iterator<char>(f), {});
}

static uint32_t u32(const char *p) {
  uint32_t v;
  memcpy(&v, p, 4);
  return v;
}

// The DXIL part's data: the program header, then the bitcode header.
static const char *dxil_part(const std::vector<char> &c) {
  if (c.size() < 32)
    return nullptr;
  for (uint32_t i = 0, n = u32(c.data() + 28); i < n; i++) {
    uint32_t offset = u32(c.data() + 32 + 4 * i);
    if (offset + 32 <= c.size() && !memcmp(c.data() + offset, "DXIL", 4))
      return c.data() + offset + 8;
  }
  return nullptr;
}

int main(int argc, char **argv) {
  llvm::LLVMContext context;
  context.setOpaquePointers(false);
  if (argc == 3 && !strcmp(argv[1], "--dis")) {
    auto c = read(argv[2]);
    const char *part = dxil_part(c);
    if (!part)
      return 1;
    llvm::StringRef bitcode(part + 8 + u32(part + 16), u32(part + 20));
    auto module = llvm::parseBitcodeFile(
        llvm::MemoryBufferRef(bitcode, "dxil"), context);
    if (!module) {
      llvm::errs() << module.takeError() << "\n";
      return 1;
    }
    (*module)->print(llvm::outs(), nullptr);
    return 0;
  }
  if (argc != 4)
    return 2;
  llvm::SMDiagnostic error;
  auto module = llvm::parseAssemblyFile(argv[1], error, context);
  if (!module) {
    error.print(argv[0], llvm::errs());
    return 1;
  }
  auto c = read(argv[2]);
  const char *part = dxil_part(c);
  if (!part)
    return 1;
  llvm::SmallVector<char, 0> bitcode;
  llvm::raw_svector_ostream os(bitcode);
  llvm::WriteBitcodeToFile(*module, os);
  while (bitcode.size() % 4)
    bitcode.push_back(0);

  uint32_t data = 24 + (uint32_t)bitcode.size();
  uint32_t header[] = {
      0x43425844u, 0, 0, 0, 0, 1, 44 + data, 1, 36,
      u32("DXIL"), data,
      u32(part), data / 4,
      u32(part + 8), u32(part + 12), 16, (uint32_t)bitcode.size()};
  std::ofstream out(argv[3], std::ios::binary);
  out.write((const char *)header, sizeof(header));
  out.write(bitcode.data(), bitcode.size());
  return out ? 0 : 1;
}
