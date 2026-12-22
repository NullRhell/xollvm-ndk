#pragma once

#include "llvm/Transforms/Obfuscator/LLVMCompat.h"
#include "llvm/IR/PassManager.h"

namespace llvm {

/// rodatasplit / rodata-split — module pass that slices eligible constant
/// integer arrays into XOR-masked fragments and reconstructs them at runtime.
class RodataSplitPass : public ObfPassInfoMixin<RodataSplitPass> {
public:
  PreservedAnalyses run(Module &M, ModuleAnalysisManager &AM);
  static bool isRequired() { return true; }
};

} // namespace llvm
