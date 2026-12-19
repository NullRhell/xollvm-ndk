#pragma once

#include "llvm/Transforms/Obfuscator/LLVMCompat.h"
#include "llvm/IR/PassManager.h"

namespace llvm {

/// Extracts one eligible natural loop from a function into a dedicated helper.
/// Selection and limits are resolved independently for each parent function.
class FunctionPartitioningPass
    : public ObfPassInfoMixin<FunctionPartitioningPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
  static bool isRequired() { return true; }
};

} // namespace llvm
