#pragma once

#include "llvm/Transforms/Obfuscator/LLVMCompat.h"
#include "llvm/IR/PassManager.h"

namespace llvm {

/// stackobf / stack-obf / stackframe — scatter eligible locals into a large
/// stack arena, optionally emit a dynamic SP shift, and (opt-in) perturb SP
/// around the function body. Aimed at Hex-Rays / IDA stack-frame recovery
/// while remaining ABI-safe on AArch64 and x86_64.
class StackObfPass : public ObfPassInfoMixin<StackObfPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
  static bool isRequired() { return true; }
};

} // namespace llvm
