#pragma once
#include "llvm/Transforms/Obfuscator/LLVMCompat.h"

#include "llvm/IR/PassManager.h"

namespace llvm {

	/// icall — replace eligible direct calls/invokes with indirect calls.
	/// The default runtime-resolver mode is function-local; mode=table keeps
	/// the legacy encrypted pointer-table implementation.
	class IndirectCallPass : public ObfPassInfoMixin<IndirectCallPass> {
	public:
		PreservedAnalyses run(Function& F, FunctionAnalysisManager& AM);
		static bool isRequired() { return true; }
	};

} // namespace llvm
