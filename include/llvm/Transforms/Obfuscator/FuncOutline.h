#pragma once

#include "llvm/Transforms/Obfuscator/LLVMCompat.h"
#include "llvm/IR/PassManager.h"

namespace llvm {

/// outline / func-outline — extract eligible internal basic blocks into
/// internal noinline micro-functions named `.obf.out.<hex>`. Distinct from
/// the conservative `foutline` pass, which keeps a narrower scalar-only
/// policy and `.foutline.` helper names.
class FuncOutlinePass : public ObfPassInfoMixin<FuncOutlinePass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
  static bool isRequired() { return true; }
};

} // namespace llvm
