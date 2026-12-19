#pragma once

#include "llvm/Transforms/Obfuscator/LLVMCompat.h"
#include "llvm/IR/PassManager.h"

namespace llvm {

/// Extracts a small, eligible non-entry basic block into a private helper.
/// This is distinct from fpart, which extracts natural loops.
class FunctionOutlinePass : public ObfPassInfoMixin<FunctionOutlinePass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
  static bool isRequired() { return true; }
};

} // namespace llvm
