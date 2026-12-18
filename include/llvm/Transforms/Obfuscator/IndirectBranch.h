#pragma once
#include "llvm/Transforms/Obfuscator/LLVMCompat.h"

#include "llvm/IR/PassManager.h"

namespace llvm {

	/// indbr — replace direct branches with indirectbr through an encrypted
	/// blockaddress table. See EncryptedPtrTable.h for the PIC strategy.
	class IndirectBranchPass : public ObfPassInfoMixin<IndirectBranchPass> {
	public:
		PreservedAnalyses run(Function& F, FunctionAnalysisManager& AM);
		static bool isRequired() { return true; }
	};

} // namespace llvm
