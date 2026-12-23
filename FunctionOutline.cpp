#include "llvm/Transforms/Obfuscator/FunctionOutline.h"

#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/EHUtils.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"
#include "llvm/Transforms/Utils/CodeExtractor.h"

#include <string>

using namespace llvm;

#define DEBUG_TYPE "foutline"

STATISTIC(OutlinedBasicBlocks, "Basic blocks extracted into helper functions");

namespace {

static bool isFrameSensitiveCall(const CallBase &CB) {
  const Function *Callee = CB.getCalledFunction();
  if (!Callee)
    return false;

  StringRef Name = Callee->getName();
  return Name.starts_with("llvm.va_start") ||
         Name.starts_with("llvm.va_copy") ||
         Name.starts_with("llvm.va_end") ||
         Name.starts_with("llvm.stacksave") ||
         Name.starts_with("llvm.stackrestore") ||
         Name.starts_with("llvm.localescape") ||
         Name.starts_with("llvm.localrecover") ||
         Name.starts_with("llvm.stackprotector") ||
         Name.starts_with("llvm.get.dynamic.area.offset") ||
         Name.starts_with("llvm.frameaddress") ||
         Name.starts_with("llvm.returnaddress") ||
         Name.starts_with("llvm.coro.") ||
         Name.starts_with("llvm.experimental.coro.") ||
         Name.starts_with("llvm.experimental.gc.") ||
         Name.contains("with.overflow");
}

static bool hasCoroutineOrStackFrameIntrinsic(const Function &F) {
  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      const auto *CB = dyn_cast<CallBase>(&I);
      if (CB && isFrameSensitiveCall(*CB))
        return true;
    }
  }
  return false;
}

static bool isOutlineCandidate(const Function &F, const BasicBlock &BB,
                               const FunctionOutlineConfig &Cfg) {
  if (&BB == &F.getEntryBlock() || BB.size() < Cfg.minInsts ||
      BB.size() > Cfg.maxInsts)
    return false;

  if (BB.hasAddressTaken() || BB.isEHPad() ||
      llvm::obf::isInEHRegion(const_cast<BasicBlock *>(&BB)))
    return false;

  // Generated-function filtering uses the shared obfuscator marker helper from Utils.h.
// Keep the first implementation deliberately narrow: unconditional
  // branch/return blocks only. Conditional multi-exit regions are left to a
  // later version with dedicated PHI and multi-exit runtime coverage.
  if (const auto *BI = dyn_cast<BranchInst>(BB.getTerminator())) {
    if (!BI->isUnconditional())
      return false;
  } else if (!isa<ReturnInst>(BB.getTerminator())) {
    return false;
  }

  if (!BB.phis().empty())
    return false;

  for (const Instruction &I : BB) {
    if (isa<AllocaInst, InvokeInst, CallBrInst, IndirectBrInst, ResumeInst,
            CatchSwitchInst, CatchPadInst, CleanupPadInst, CatchReturnInst,
            CleanupReturnInst, LifetimeIntrinsic>(I))
      return false;

    if (const auto *CB = dyn_cast<CallBase>(&I)) {
      if (CB->isMustTailCall() || CB->isInlineAsm() ||
          CB->getNumOperandBundles() != 0 || CB->getFunctionType()->isVarArg() ||
          CB->hasFnAttr(Attribute::ReturnsTwice) ||
          isFrameSensitiveCall(*CB))
        return false;

      if (const Function *Callee = CB->getCalledFunction())
        if (Callee->hasFnAttribute(Attribute::ReturnsTwice))
          return false;

      for (unsigned ArgNo = 0; ArgNo < CB->arg_size(); ++ArgNo) {
        if (CB->paramHasAttr(ArgNo, Attribute::InAlloca) ||
            CB->paramHasAttr(ArgNo, Attribute::Preallocated) ||
            CB->paramHasAttr(ArgNo, Attribute::SwiftError) ||
            CB->paramHasAttr(ArgNo, Attribute::SwiftSelf))
          return false;
      }
    }
  }
  return true;
}

static bool hasUnsafeOutlineInputs(const Function &F,
                                      const SetVector<Value *> &Inputs) {
  const DataLayout &DL = F.getParent()->getDataLayout();
  for (Value *V : Inputs) {
    if (!V)
      return true;

    // At -O0, scalar parameters and temporaries commonly live in static
    // entry-block allocas. Passing such an alloca pointer to the outlined
    // helper preserves the same stack object and enables the normal test
    // harness to exercise this pass without first promoting every slot.
    if (const auto *AI = dyn_cast<AllocaInst>(V)) {
      if (!AI->isStaticAlloca() || AI->getParent() != &F.getEntryBlock() ||
          AI->isSwiftError() || AI->isUsedWithInAlloca() ||
          AI->getAddressSpace() != DL.getAllocaAddrSpace() ||
          llvm::obf::hasObfInstTag(*AI))
        return true;
      continue;
    }

    // Other pointer, token, aggregate and vector inputs remain excluded.
    if (!V->getType()->isIntegerTy() && !V->getType()->isFloatingPointTy())
      return true;

    if (const auto *Arg = dyn_cast<Argument>(V))
      if (Arg->hasSwiftErrorAttr())
        return true;

    for (const User *U : V->users()) {
      const auto *CB = dyn_cast<CallBase>(U);
      if (!CB)
        continue;
      for (unsigned I = 0; I < CB->arg_size(); ++I) {
        if (CB->getArgOperand(I) != V)
          continue;
        if (CB->paramHasAttr(I, Attribute::SwiftError) ||
            CB->paramHasAttr(I, Attribute::SwiftSelf) ||
            CB->paramHasAttr(I, Attribute::InAlloca) ||
            CB->paramHasAttr(I, Attribute::Preallocated))
          return true;
      }
    }
  }
  return false;
}

} // namespace

PreservedAnalyses FunctionOutlinePass::run(Function &F,
                                            FunctionAnalysisManager &AM) {
  if (F.isDeclaration() || F.empty() ||
      F.isVarArg() || F.hasFnAttribute(Attribute::Naked) ||
      F.hasFnAttribute(Attribute::ReturnsTwice) ||
      llvm::obf::isObfGenerated(F))
    return PreservedAnalyses::all();

  if (hasCoroutineOrStackFrameIntrinsic(F))
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx Ctx(F, AM, "foutline");
  auto PC = Ctx.OC.getPassConfig("foutline");
  if (!PC || !PC->enabled)
    return PreservedAnalyses::all();

  FunctionOutlineConfig Cfg = FunctionOutlineConfig::fromPassConfig(*PC);
  if (!Cfg.validate() || !Cfg.enable || Cfg.prob == 0)
    return PreservedAnalyses::all();

  SmallVector<BasicBlock *, 32> Candidates;
  for (BasicBlock &BB : F)
    if (isOutlineCandidate(F, BB, Cfg))
      Candidates.push_back(&BB);

  unsigned Outlined = 0;
  for (BasicBlock *BB : Candidates) {
    if (Cfg.maxSites && Outlined >= Cfg.maxSites)
      break;
    if (Ctx.R.range(100) >= static_cast<uint32_t>(Cfg.prob))
      continue;

    SmallVector<BasicBlock *, 1> Region{BB};
    CodeExtractor Extractor(Region);
    if (!Extractor.isEligible())
      continue;

    CodeExtractorAnalysisCache CEAC(F);
    SetVector<Value *> SinkCandidates, HoistCandidates;
    BasicBlock *CommonExit = nullptr;
    Extractor.findAllocas(CEAC, SinkCandidates, HoistCandidates, CommonExit);

    SetVector<Value *> Inputs, Outputs;
    Extractor.findInputsOutputs(Inputs, Outputs, SinkCandidates);
    if (hasUnsafeOutlineInputs(F, Inputs) || Outputs.size() > 1)
      continue;

    // Only extract when outputs can be represented directly by the helper's
    // return/argument interface; CodeExtractor handles multiple outputs, but
    // the initial Android-focused policy avoids aggregate/pointer outputs.
    bool UnsafeOutput = false;
    for (Value *V : Outputs)
      if (!V || (!V->getType()->isIntegerTy() &&
                 !V->getType()->isFloatingPointTy())) {
        UnsafeOutput = true;
        break;
      }
    if (UnsafeOutput)
      continue;

    Function *OutlinedFn = Extractor.extractCodeRegion(CEAC);
    if (!OutlinedFn)
      continue;

    std::string HelperName =
        F.getName().str() + ".foutline." + std::to_string(Outlined + 1);
    OutlinedFn->setName(HelperName);
    llvm::obf::markObfNoInline(*OutlinedFn);
    llvm::obf::obfuscateExtractedHelper(F, *OutlinedFn, AM);

    ++OutlinedBasicBlocks;
    ++Outlined;
  }

  if (!Outlined) {
    if (ObfVerbose)
      errs() << "[foutline] no eligible blocks in " << F.getName() << "\n";
    return PreservedAnalyses::all();
  }

  if (ObfVerbose)
    errs() << "[foutline] " << F.getName() << ": extracted " << Outlined
           << " block(s)\n";

  return PreservedAnalyses::none();
}
