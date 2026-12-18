#pragma once
#include "llvm/Transforms/Obfuscator/LLVMCompat.h"

#include "llvm/IR/PassManager.h"

namespace llvm {

	/// icall — replace eligible direct calls/invokes with indirect calls
	/// resolved through an encrypted function-pointer table.
	class IndirectCallPass : public ObfPassInfoMixin<IndirectCallPass> {
	public:
		PreservedAnalyses run(Function& F, FunctionAnalysisManager& AM);
		static bool isRequired() { return true; }
	};

} // namespace llvm
