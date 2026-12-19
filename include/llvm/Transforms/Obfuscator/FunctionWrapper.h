#pragma once

#include "llvm/Transforms/Obfuscator/LLVMCompat.h"
#include "llvm/IR/PassManager.h"

namespace llvm {

/// fw — add a private forwarding-wrapper chain at selected direct call sites.
/// The pass is function-scoped: every annotated caller gets independent
/// selection, depth, and wrapper functions.
class FunctionWrapperPass : public ObfPassInfoMixin<FunctionWrapperPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
  static bool isRequired() { return true; }
};

} // namespace llvm
