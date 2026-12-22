#pragma once

#include "llvm/Transforms/Obfuscator/LLVMCompat.h"
#include "llvm/IR/PassManager.h"

namespace llvm {

/// stub / exportstub — extract a function body into a hidden internal
/// noinline implementation and leave the original symbol as a thin
/// forwarding stub. The module pass runs before the function driver so
/// the extracted implementation inherits the remaining obfuscation
/// pipeline. The function pass is a fallback when the driver still sees
/// `stub` on a function the module pass did not rewrite.
class ExportStubPass : public ObfPassInfoMixin<ExportStubPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
  static bool isRequired() { return true; }
};

class ExportStubModulePass : public ObfPassInfoMixin<ExportStubModulePass> {
public:
  PreservedAnalyses run(Module &M, ModuleAnalysisManager &MAM);
  static bool isRequired() { return true; }
};

} // namespace llvm
