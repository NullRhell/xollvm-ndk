#pragma once
#include "llvm/Transforms/Obfuscator/LLVMCompat.h"

#include "llvm/IR/PassManager.h"

namespace llvm {

	/// indgv — replace eligible direct global-variable references with calls
	/// to an independent private per-function switch resolver (no shared
	/// pointer table or pool). Resolved addresses remain visible in IR.
	class IndirectGlobalPass : public ObfPassInfoMixin<IndirectGlobalPass> {
	public:
		PreservedAnalyses run(Function& F, FunctionAnalysisManager& AM);
		static bool isRequired() { return true; }
	};

} // namespace llvm
