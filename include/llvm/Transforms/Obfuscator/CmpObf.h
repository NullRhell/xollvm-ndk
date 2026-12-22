#pragma once

#include "llvm/Transforms/Obfuscator/LLVMCompat.h"
#include "llvm/IR/PassManager.h"

namespace llvm {

/// cmpobf / cmp-obf / cmp — rewrite eligible integer ICmpInst predicates
/// into MBA-equivalent zero tests and widened subtraction compares.
class CmpObfPass : public ObfPassInfoMixin<CmpObfPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
  static bool isRequired() { return true; }
};

} // namespace llvm
