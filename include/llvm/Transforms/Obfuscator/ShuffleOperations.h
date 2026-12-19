#pragma once
#include "llvm/Transforms/Obfuscator/LLVMCompat.h"
#include "llvm/IR/PassManager.h"

namespace llvm {
class ShuffleOperationsPass : public ObfPassInfoMixin<ShuffleOperationsPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
  static bool isRequired() { return true; }
};
} // namespace llvm
