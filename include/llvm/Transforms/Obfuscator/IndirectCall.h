#pragma once
#include "llvm/Transforms/Obfuscator/LLVMCompat.h"

#include "llvm/IR/PassManager.h"

namespace llvm {

  /// icall — replace eligible direct calls/invokes with indirect calls.
  /// Each eligible call site owns two relative-address cells and one
  /// private read-only target-key cell; no shared data structures are used.
  /// No shared pointer table, constructor, or guard is emitted.
  class IndirectCallPass : public ObfPassInfoMixin<IndirectCallPass> {
  public:
    PreservedAnalyses run(Function& F, FunctionAnalysisManager& AM);
    static bool isRequired() { return true; }
  };

} // namespace llvm
