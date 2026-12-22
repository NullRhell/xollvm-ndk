#pragma once

#include "llvm/Transforms/Obfuscator/LLVMCompat.h"
#include "llvm/IR/PassManager.h"

namespace llvm {
class Module;

/// Embed an Obfusheader-style, decompiler-visible watermark in a module.
/// The optional marker is retained through a global constructor and a
/// volatile read in a noinline anchor function. Returns true when inserted.
bool addArchaicWatermark(Module &M);

/// Per-function watermark: plant a plaintext string and a volatile pointer
/// anchor in the annotated function so IDA/Ghidra show the text in
/// pseudocode and xrefs. Runs late so flattening/vm/indgv cannot hide it.
class FunctionWatermarkPass : public ObfPassInfoMixin<FunctionWatermarkPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
  static bool isRequired() { return true; }
};
} // namespace llvm
