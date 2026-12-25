#include "llvm/Transforms/Obfuscator/FunctionPartitioning.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/EHUtils.h"
#include "llvm/Transforms/Obfuscator/ObfuscationAnnotationAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/Utils.h"
#include "llvm/Transforms/Utils/CodeExtractor.h"

#include <algorithm>
#include <unordered_map>

using namespace llvm;

namespace {

void collectLoopsInnermostFirst(Loop &L, SmallVectorImpl<Loop *> &Out) {
  for (Loop *SubLoop : L.getSubLoops())
    collectLoopsInnermostFirst(*SubLoop, Out);
  Out.push_back(&L);
}

bool hasUnsupportedRegionIR(const Function &F,
                            ArrayRef<BasicBlock *> Blocks) {
  // The first implementation deliberately rejects constructs requiring
  // additional ABI/EH/coroutine validation.
  if (F.isVarArg() || F.hasFnAttribute(Attribute::Naked) ||
      F.hasFnAttribute(Attribute::ReturnsTwice))
    return true;

  for (BasicBlock *BB : Blocks) {
    if (!BB || BB->hasAddressTaken() || BB->isEHPad() ||
        llvm::obf::isInEHRegion(BB))
      return true;

    for (Instruction &I : *BB) {
      if (isa<AllocaInst, InvokeInst, CallBrInst, IndirectBrInst, ResumeInst,
              CatchSwitchInst, CatchPadInst, CleanupPadInst, CatchReturnInst,
              CleanupReturnInst>(I))
        return true;

      if (const auto *CI = dyn_cast<CallInst>(&I))
        if (CI->isMustTailCall())
          return true;

      // Moving returns_twice calls or coroutine/GC state intrinsics into a
      // helper can change stack-frame and suspension semantics.
      if (const auto *CB = dyn_cast<CallBase>(&I)) {
        if (CB->hasFnAttr(Attribute::ReturnsTwice))
          return true;
        if (const Function *Callee = CB->getCalledFunction()) {
          StringRef Name = Callee->getName();
          if (Name.starts_with("llvm.coro.") ||
              Name.starts_with("llvm.experimental.coro.") ||
              Name.starts_with("llvm.experimental.gc.") ||
              Name == "llvm.localescape" || Name == "llvm.localrecover")
            return true;
        }
      }
    }
  }
  return false;
}

unsigned countInstructions(ArrayRef<BasicBlock *> Blocks) {
  unsigned Count = 0;
  for (const BasicBlock *BB : Blocks)
    Count += static_cast<unsigned>(BB->size());
  return Count;
}

} // namespace

PreservedAnalyses
FunctionPartitioningPass::run(Function &F, FunctionAnalysisManager &AM) {
  if (F.isDeclaration() || F.empty())
    return PreservedAnalyses::all();

  const ObfuscationConfig &ObfCfg = getObfConfig(F, AM);
  const auto PassCfg = ObfCfg.getPassConfig("fpart");
  if (!PassCfg)
    return PreservedAnalyses::all();

  FunctionPartitioningConfig Cfg =
      FunctionPartitioningConfig::fromPassConfig(*PassCfg);
  if (!Cfg.enable || !Cfg.validate()) {
    if (ObfVerbose)
      errs() << "[fpart] configuração inválida em " << F.getName()
             << "; transformação ignorada\n";
    return PreservedAnalyses::all();
  }

  LoopInfo &LI = AM.getResult<LoopAnalysis>(F);
  DominatorTree &DT = AM.getResult<DominatorTreeAnalysis>(F);

  SmallVector<Loop *, 16> Candidates;
  for (Loop *TopLevel : LI)
    collectLoopsInnermostFirst(*TopLevel, Candidates);

  // Raw pointer comparison as a tie-break depends on allocator/layout, not
  // program semantics: identical source with the same obfuscation seed could
  // then select a different loop to extract between two otherwise-identical
  // compiler invocations, undermining deterministic/reproducible builds.
  // Break ties with each header's position in the function instead, which is
  // stable for a given IR.
  std::unordered_map<const BasicBlock *, unsigned> BlockOrder;
  {
    unsigned Idx = 0;
    for (const BasicBlock &BB : F)
      BlockOrder[&BB] = Idx++;
  }

  std::sort(Candidates.begin(), Candidates.end(),
            [&BlockOrder](const Loop *A, const Loop *B) {
    if (A->getLoopDepth() != B->getLoopDepth())
      return A->getLoopDepth() > B->getLoopDepth();
    if (A->getNumBlocks() != B->getNumBlocks())
      return A->getNumBlocks() < B->getNumBlocks();
    return BlockOrder.at(A->getHeader()) < BlockOrder.at(B->getHeader());
  });

  for (Loop *L : Candidates) {
    if (!L->getLoopPreheader() || !L->getLoopLatch())
      continue;

    SmallVector<BasicBlock *, 16> Region(L->block_begin(), L->block_end());
    if (Region.size() < Cfg.minBlocks || Region.size() > Cfg.maxBlocks)
      continue;
    if (Region.empty() || Region.front() != L->getHeader())
      continue;

    const unsigned InstCount = countInstructions(Region);
    if (InstCount < Cfg.minInsts || InstCount > Cfg.maxInsts)
      continue;
    if (hasUnsupportedRegionIR(F, Region))
      continue;

    CodeExtractorAnalysisCache CEAC(F);
    CodeExtractor Extractor(
        Region, &DT,
        /*AggregateArgs=*/false,
        /*BFI=*/nullptr,
        /*BPI=*/nullptr,
        /*AC=*/nullptr,
        /*AllowVarArgs=*/false,
        /*AllowAlloca=*/false,
        /*AllocationBlock=*/nullptr,
        /*Suffix=*/"fpart");

    if (!Extractor.isEligible())
      continue;

    Function *Outlined = Extractor.extractCodeRegion(CEAC);
    if (!Outlined)
      continue;

    // Keep the helper as an observable call boundary after extraction.
    llvm::obf::markObfNoInline(*Outlined);
    llvm::obf::obfuscateExtractedHelper(F, *Outlined, AM);

    if (ObfVerbose)
      errs() << "[fpart] " << F.getName() << " -> " << Outlined->getName()
             << " (" << Region.size() << " blocos, " << InstCount
             << " instruções)\n";

    // CodeExtractor changed the function body and the helper was added to the
    // module. All analyses attached to the original function are now stale.
    return PreservedAnalyses::none();
  }

  if (ObfVerbose)
    errs() << "[fpart] nenhum loop elegível em " << F.getName()
           << " (EH, varargs, alloca, musttail e CFG indireto são ignorados)\n";
  return PreservedAnalyses::all();
}
