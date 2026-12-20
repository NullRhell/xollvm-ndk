#pragma once
#include "llvm/Transforms/Obfuscator/LLVMCompat.h"

#include "llvm/IR/PassManager.h"

namespace llvm {

	/// indgv — replace eligible direct global-variable references with
	/// indirect loads through a dedicated per-function global resolver.
	class IndirectGlobalPass : public ObfPassInfoMixin<IndirectGlobalPass> {
	public:
		PreservedAnalyses run(Function& F, FunctionAnalysisManager& AM);
		static bool isRequired() { return true; }
	};

} // namespace llvm
