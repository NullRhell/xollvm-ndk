#pragma once
#include "llvm/Transforms/Obfuscator/LLVMCompat.h"

#include "llvm/IR/PassManager.h"

namespace llvm {

  /// icall — replace eligible direct calls/invokes with indirect calls.
  /// Each eligible call site owns an independent encrypted relative-address
  /// cell. No shared pointer table, initializer, or guard is emitted.
  class IndirectCallPass : public ObfPassInfoMixin<IndirectCallPass> {
  public:
    PreservedAnalyses run(Function& F, FunctionAnalysisManager& AM);
    static bool isRequired() { return true; }
  };

} // namespace llvm
