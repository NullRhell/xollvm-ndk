#pragma once
#include "llvm/Transforms/Obfuscator/LLVMCompat.h"

#include "llvm/IR/PassManager.h"

namespace llvm {

  /// icall — replace eligible direct calls/invokes with indirect calls.
  /// Each eligible call site owns two independent relative-address cells:
  /// an API-call indirection layer and the icall target-encoding layer.
  /// No shared pointer table, constructor, or guard is emitted.
  class IndirectCallPass : public ObfPassInfoMixin<IndirectCallPass> {
  public:
    PreservedAnalyses run(Function& F, FunctionAnalysisManager& AM);
    static bool isRequired() { return true; }
  };

} // namespace llvm
