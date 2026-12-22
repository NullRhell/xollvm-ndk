#pragma once
#include "llvm/Transforms/Obfuscator/LLVMCompat.h"

#include "llvm/IR/PassManager.h"

namespace llvm {

  /// icall — replace eligible direct calls/invokes with indirect calls.
  /// Targets are stored in a shuffled encoded table with decoy slots.
  /// Level 1 uses a static relative table; levels 2/3 (and external=include)
  /// fill a writable table from an .init_array constructor and apply a
  /// runtime mask. The original CallBase ABI, bundles, and invoke edges
  /// are preserved.
  class IndirectCallPass : public ObfPassInfoMixin<IndirectCallPass> {
  public:
    PreservedAnalyses run(Function& F, FunctionAnalysisManager& AM);
    static bool isRequired() { return true; }
  };

} // namespace llvm
