#include "llvm/Transforms/Obfuscator/BasicBlockDuplication.h"

#include "llvm/ADT/Statistic.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/ValueMapper.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include <algorithm>

using namespace llvm;

#define DEBUG_TYPE "obf-bb-duplication"

STATISTIC(NumDuplicatedBlocks, "Number of duplicated basic blocks");

namespace {

static bool isPureDuplicableInstruction(const Instruction &I) {
  if (I.isTerminator() || I.isEHPad() || isa<PHINode>(I) ||
      isa<DbgInfoIntrinsic>(I) || I.mayHaveSideEffects())
    return false;

  // Ordinary non-volatile, non-atomic integer loads are safe here: the clone
  // replaces one predecessor edge rather than speculating an extra execution.
  if (const auto *LI = dyn_cast<LoadInst>(&I))
    return LI->isSimple() && LI->getType()->isIntegerTy();

  if (I.mayReadOrWriteMemory())
    return false;

  if (const auto *BO = dyn_cast<BinaryOperator>(&I))
    return BO->getType()->isIntegerTy();

  if (const auto *CI = dyn_cast<ICmpInst>(&I))
    return CI->getOperand(0)->getType()->isIntegerTy() &&
           CI->getOperand(1)->getType()->isIntegerTy();

  if (const auto *CI = dyn_cast<CastInst>(&I))
    return CI->getType()->isIntegerTy() &&
           CI->getOperand(0)->getType()->isIntegerTy();

  if (const auto *SI = dyn_cast<SelectInst>(&I))
    return SI->getType()->isIntegerTy();

  if (const auto *FI = dyn_cast<FreezeInst>(&I))
    return FI->getType()->isIntegerTy();

  return false;
}

static bool hasOnlyLocalOrSuccessorPhiUses(
    BasicBlock &BB, const SmallPtrSetImpl<BasicBlock *> &Successors) {
  for (Instruction &I : BB) {
    if (I.isTerminator())
      continue;
    for (User *U : I.users()) {
      auto *UserI = dyn_cast<Instruction>(U);
      if (!UserI)
        return false;
      if (UserI->getParent() == &BB)
        continue;
      auto *PN = dyn_cast<PHINode>(UserI);
      if (!PN || !Successors.contains(PN->getParent()))
        return false;
      int Idx = PN->getBasicBlockIndex(&BB);
      if (Idx < 0 || PN->getIncomingValue(Idx) != &I)
        return false;
    }
  }
  return true;
}

static bool collectSuccessorPhis(
    BasicBlock &BB, SmallPtrSetImpl<BasicBlock *> &Successors) {
  auto *BI = dyn_cast<BranchInst>(BB.getTerminator());
  if (!BI)
    return false;

  for (unsigned I = 0; I < BI->getNumSuccessors(); ++I) {
    BasicBlock *Succ = BI->getSuccessor(I);
    if (Succ == &BB || Successors.contains(Succ))
      return false; // Avoid self-loops and duplicate successor edges.
    Successors.insert(Succ);
  }

  for (BasicBlock *Succ : Successors) {
    for (PHINode &PN : Succ->phis()) {
      if (PN.getBasicBlockIndex(&BB) < 0)
        return false;
    }
  }
  return true;
}

static bool isEligibleBlock(BasicBlock &BB,
                            SmallPtrSetImpl<BasicBlock *> &Successors) {
  if (BB.isEHPad() || BB.size() < 2 ||
      !isa<BranchInst>(BB.getTerminator()))
    return false;

  // The initial implementation deliberately excludes PHIs in the source
  // block, exceptional control flow, calls, stores, and non-simple memory ops.
  if (BB.begin() != BB.end() && isa<PHINode>(BB.front()))
    return false;

  for (Instruction &I : BB) {
    if (I.isTerminator())
      continue;
    if (!isPureDuplicableInstruction(I))
      return false;
  }

  if (!collectSuccessorPhis(BB, Successors))
    return false;
  return hasOnlyLocalOrSuccessorPhiUses(BB, Successors);
}

static bool hasSingleEdgeTo(BasicBlock &Pred, BasicBlock &Target,
                            unsigned &SuccessorIndex) {
  auto *BI = dyn_cast<BranchInst>(Pred.getTerminator());
  if (!BI)
    return false;
  unsigned Matches = 0;
  for (unsigned I = 0; I < BI->getNumSuccessors(); ++I) {
    if (BI->getSuccessor(I) == &Target) {
      SuccessorIndex = I;
      ++Matches;
    }
  }
  return Matches == 1;
}

} // namespace

PreservedAnalyses BasicBlockDuplicationPass::run(
    Function &F, FunctionAnalysisManager &AM) {
  if (F.isDeclaration() || F.size() < 3)
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx PassCtx(F, AM, "bbdup");
  auto PC = PassCtx.OC.getPassConfig("bbdup");
  if (!PC)
    return PreservedAnalyses::all();

  BasicBlockDuplicationConfig Cfg =
      BasicBlockDuplicationConfig::fromPassConfig(*PC);
  if (!Cfg.validate() || !Cfg.enable || Cfg.prob == 0)
    return PreservedAnalyses::all();

  auto &FOC = *AM.getResult<FunctionObfContextAnalysis>(F);
  if (F.hasFnAttribute(Attribute::Naked) ||
      F.hasFnAttribute(Attribute::ReturnsTwice) ||
      F.hasFnAttribute("presplitcoroutine") ||
      F.hasFnAttribute("interrupt") || FOC.HasEHPad || FOC.HasCallBr ||
      FOC.HasMustTail || FOC.HasIndirectBr) {
    llvm::obf::recordObfPassSkip(FOC, "bbdup",
                                 "unsupported_function_shape");
    return PreservedAnalyses::all();
  }

  SmallVector<BasicBlock *, 32> Candidates;
  for (BasicBlock &BB : F) {
    SmallPtrSet<BasicBlock *, 8> Successors;
    if (!isEligibleBlock(BB, Successors))
      continue;

    SmallPtrSet<BasicBlock *, 8> UniquePreds;
    for (BasicBlock *Pred : predecessors(&BB))
      UniquePreds.insert(Pred);
    if (UniquePreds.size() < 2)
      continue;

    bool HasEligiblePred = false;
    for (BasicBlock *Pred : UniquePreds) {
      unsigned SuccIndex = 0;
      if (Pred != &BB && hasSingleEdgeTo(*Pred, BB, SuccIndex)) {
        HasEligiblePred = true;
        break;
      }
    }
    if (HasEligiblePred)
      Candidates.push_back(&BB);
  }

  auto SelectRng = PassCtx.R.fork("block-selection");
  auto PredRng = PassCtx.R.fork("predecessor-selection");
  unsigned Duplicated = 0;
  for (BasicBlock *BB : Candidates) {
    if (Cfg.maxSites != 0 && Duplicated >= Cfg.maxSites)
      break;
    if (!BB->getParent())
      continue;
    if (SelectRng.range(100) >= Cfg.prob)
      continue;

    SmallPtrSet<BasicBlock *, 8> Successors;
    if (!isEligibleBlock(*BB, Successors))
      continue;

    SmallVector<BasicBlock *, 8> Preds;
    SmallPtrSet<BasicBlock *, 8> SeenPreds;
    for (BasicBlock *Pred : predecessors(BB)) {
      unsigned SuccIndex = 0;
      if (Pred != BB && !SeenPreds.contains(Pred) &&
          hasSingleEdgeTo(*Pred, *BB, SuccIndex)) {
        SeenPreds.insert(Pred);
        Preds.push_back(Pred);
      }
    }
    if (Preds.empty())
      continue;

    BasicBlock *ChosenPred = Preds[PredRng.range(
        static_cast<uint32_t>(Preds.size()))];
    unsigned ChosenSuccIndex = 0;
    if (!hasSingleEdgeTo(*ChosenPred, *BB, ChosenSuccIndex))
      continue;

    // Validate all outgoing PHI edges before mutating the function. This
    // keeps failure atomic: no partially-added incoming values are possible.
    bool PhiInputsValid = true;
    for (BasicBlock *Succ : Successors)
      for (PHINode &PN : Succ->phis())
        if (PN.getBasicBlockIndex(BB) < 0)
          PhiInputsValid = false;
    if (!PhiInputsValid)
      continue;

    ValueToValueMapTy VMap;
    BasicBlock *Clone = CloneBasicBlock(BB, VMap, ".bbdup", &F);
    for (Instruction &I : *Clone)
      RemapInstruction(&I, VMap, RF_IgnoreMissingLocals);

    // Each successor PHI gets the value produced by the cloned block.
    for (BasicBlock *Succ : Successors) {
      for (PHINode &PN : Succ->phis()) {
        int Idx = PN.getBasicBlockIndex(BB);
        Value *Incoming = PN.getIncomingValue(Idx);
        if (Value *Mapped = VMap.lookup(Incoming))
          Incoming = Mapped;
        PN.addIncoming(Incoming, Clone);
      }
    }

    auto *PredBranch = cast<BranchInst>(ChosenPred->getTerminator());
    PredBranch->setSuccessor(ChosenSuccIndex, Clone);
    ++NumDuplicatedBlocks;
    ++Duplicated;
  }

  if (Duplicated == 0) {
    if (Candidates.empty())
      llvm::obf::recordObfPassSkip(FOC, "bbdup",
                                   "no_safe_multi_predecessor_blocks");
    return PreservedAnalyses::all();
  }

  return PreservedAnalyses::none();
}
