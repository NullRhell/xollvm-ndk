#pragma once

#include "llvm/Transforms/Obfuscator/LLVMCompat.h"
#include "llvm/IR/PassManager.h"

namespace llvm {

/// bogusfuncs / bogus-funcs — emit realistic internal noinline decoy
/// functions (`.obf.aux.<hex>`) and anchor them from the annotated
/// function through a runtime-false volatile opaque branch.
class BogusFuncsPass : public ObfPassInfoMixin<BogusFuncsPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
  static bool isRequired() { return true; }
};

} // namespace llvm
