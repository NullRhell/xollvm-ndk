#include "llvm/Transforms/Obfuscator/Utils.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Obfuscator/IndirectBranch.h"
#include "llvm/Transforms/Obfuscator/IndirectCall.h"
#include "llvm/Transforms/Obfuscator/IndirectGlobal.h"
#include "llvm/Transforms/Obfuscator/ObfuscationAnnotationAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/StructAccess.h"

using namespace llvm;

namespace llvm::obf {

void obfuscateExtractedHelper(Function &Parent, Function &Helper,
                              FunctionAnalysisManager &AM) {
  markObfNoInline(Helper);
  markObfExtracted(Helper);
  Helper.removeFnAttr(GeneratedFnAttr);

  auto &Proxy = AM.getResult<ModuleAnalysisManagerFunctionProxy>(Parent);
  auto *Cache =
      Proxy.getCachedResult<ObfuscationAnnotationAnalysis>(*Parent.getParent());
  if (!Cache)
    return;

  ObfuscationConfig Cfg = Cache->getConfig(Parent);
  SmallVector<PassConfig, 8> Kept;
  for (const PassConfig &PC : Cfg.passes) {
    if (PC.passName == "outline" || PC.passName == "foutline" ||
        PC.passName == "fpart" || PC.passName == "stub")
      continue;
    Kept.push_back(PC);
  }
  Cfg.passes.assign(Kept.begin(), Kept.end());
  if (!Cfg.passes.empty())
    Cache->PerFunction[&Helper] = Cfg;

  if (Cfg.getPassConfig("structaccess"))
    StructAccessPass().run(Helper, AM);
  if (Cfg.getPassConfig("indbr"))
    IndirectBranchPass().run(Helper, AM);
  if (Cfg.getPassConfig("icall"))
    IndirectCallPass().run(Helper, AM);
  if (Cfg.getPassConfig("indgv"))
    IndirectGlobalPass().run(Helper, AM);
}

} // namespace llvm::obf
