#pragma once
#include "llvm/Transforms/Obfuscator/LLVMCompat.h"

#include "llvm/IR/PassManager.h"

namespace llvm {

	/// indbr — replace eligible direct branches with indirectbr using
	/// independently XOR-encoded block addresses in volatile stack cells.
	class IndirectBranchPass : public ObfPassInfoMixin<IndirectBranchPass> {
	public:
		PreservedAnalyses run(Function& F, FunctionAnalysisManager& AM);
		static bool isRequired() { return true; }
	};

} // namespace llvm
