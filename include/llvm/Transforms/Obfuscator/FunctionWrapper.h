#pragma once

#include "llvm/Transforms/Obfuscator/LLVMCompat.h"
#include "llvm/IR/PassManager.h"

namespace llvm {

class FunctionWrapperPass : public ObfPassInfoMixin<FunctionWrapperPass> {
public:
	PreservedAnalyses run(Function& F, FunctionAnalysisManager& AM);
	static bool isRequired() { return true; }
};

} // namespace llvm
