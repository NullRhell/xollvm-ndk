#pragma once

#include "llvm/Transforms/Obfuscator/LLVMCompat.h"
#include "llvm/IR/PassManager.h"

namespace llvm {

/// varsplit / var-split — split eligible local i32/i64 allocas into two
/// encoded shares that are updated on every store and recombined on load.
class VarSplitPass : public ObfPassInfoMixin<VarSplitPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
  static bool isRequired() { return true; }
};

} // namespace llvm
