#pragma once
#include "llvm/Transforms/Obfuscator/LLVMCompat.h"

#include "llvm/IR/PassManager.h"

namespace llvm {

	/// indgv — replace eligible direct global-variable references with a
	/// shuffled pointer table, decoy slots, MBA-obfuscated indices and
	/// per-site non-linear decoding. scope=module shares one table.
	class IndirectGlobalPass : public ObfPassInfoMixin<IndirectGlobalPass> {
	public:
		PreservedAnalyses run(Function& F, FunctionAnalysisManager& AM);
		static bool isRequired() { return true; }
	};

} // namespace llvm
