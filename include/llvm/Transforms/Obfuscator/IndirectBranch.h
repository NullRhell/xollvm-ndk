#pragma once
#include "llvm/Transforms/Obfuscator/LLVMCompat.h"

#include "llvm/IR/PassManager.h"

namespace llvm {

	/// indbr — replace eligible direct branches with indirectbr. On ELF the
	/// destinations are recovered from a shuffled table of PIC-safe
	/// intra-function relative offsets; other targets keep a volatile
	/// stack-cell decode.
	class IndirectBranchPass : public ObfPassInfoMixin<IndirectBranchPass> {
	public:
		PreservedAnalyses run(Function& F, FunctionAnalysisManager& AM);
		static bool isRequired() { return true; }
	};

} // namespace llvm
