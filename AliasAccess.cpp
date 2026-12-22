#include "llvm/Transforms/Obfuscator/AliasAccess.h"

#include "llvm/ADT/Statistic.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Twine.h"
#include <utility>
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

using namespace llvm;

#define DEBUG_TYPE "obf-alias-access"

STATISTIC(NumAliasAccessSlots, "Number of local allocas routed through pointer aliases");

namespace {

struct LocalSlot {
  AllocaInst *Allocation = nullptr;
  SmallVector<Instruction *, 8> Accesses;
};

static bool isSupportedAccess(Instruction &I, AllocaInst &AI) {
  if (auto *LI = dyn_cast<LoadInst>(&I))
    return LI->getPointerOperand() == &AI && !LI->isVolatile() &&
           !LI->isAtomic();
  if (auto *SI = dyn_cast<StoreInst>(&I))
    return SI->getPointerOperand() == &AI && !SI->isVolatile() &&
           !SI->isAtomic() && SI->getValueOperand() != &AI;
  return false;
}

static bool collectLocalSlot(AllocaInst &AI, LocalSlot &Slot) {
  if (!AI.isStaticAlloca() || !AI.getAllocatedType()->isSized() ||
      AI.getAddressSpace() != 0 || AI.getAlign().value() > 16)
    return false;

  auto *Count = dyn_cast<ConstantInt>(AI.getArraySize());
  if (!Count || !Count->isOne())
    return false;

  for (User *U : AI.users()) {
    auto *I = dyn_cast<Instruction>(U);
    if (!I || !isSupportedAccess(*I, AI))
      return false;
    Slot.Accesses.push_back(I);
  }

  if (Slot.Accesses.empty())
    return false;

  Slot.Allocation = &AI;
  return true;
}

static Instruction *getAfterAllocasInsertionPoint(BasicBlock &Entry) {
  Instruction *InsertPt = Entry.getTerminator();
  for (Instruction &I : Entry) {
    if (isa<PHINode>(I) || isa<AllocaInst>(I) ||
        isa<DbgInfoIntrinsic>(I))
      continue;
    InsertPt = &I;
    break;
  }
  return InsertPt;
}

} // namespace

PreservedAnalyses AliasAccessPass::run(Function &F,
                                        FunctionAnalysisManager &AM) {
  if (F.isDeclaration() || F.empty())
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx PassCtx(F, AM, "aliasaccess");
  auto PC = PassCtx.OC.getPassConfig("aliasaccess");
  if (!PC)
    return PreservedAnalyses::all();

  AliasAccessConfig Cfg = AliasAccessConfig::fromPassConfig(*PC);
  if (!Cfg.validate() || !Cfg.enable || Cfg.prob == 0)
    return PreservedAnalyses::all();

  auto &FOC = *AM.getResult<FunctionObfContextAnalysis>(F);
  if (F.hasFnAttribute(Attribute::Naked) ||
      F.hasFnAttribute(Attribute::ReturnsTwice) ||
      F.hasFnAttribute("presplitcoroutine") ||
      F.hasFnAttribute("interrupt") || FOC.HasEHPad || FOC.HasCallBr ||
      FOC.HasMustTail) {
    llvm::obf::recordObfPassSkip(FOC, "aliasaccess",
                                 "unsupported_function_shape");
    return PreservedAnalyses::all();
  }

  BasicBlock &Entry = F.getEntryBlock();
  SmallVector<LocalSlot, 16> Candidates;
  for (Instruction &I : Entry) {
    auto *AI = dyn_cast<AllocaInst>(&I);
    if (!AI)
      continue;
    LocalSlot Slot;
    if (collectLocalSlot(*AI, Slot))
      Candidates.push_back(std::move(Slot));
  }

  auto SelectRng = PassCtx.R.fork("local-pointer-aliases");
  unsigned Rewritten = 0;
  for (LocalSlot &Slot : Candidates) {
    if (Cfg.maxSites != 0 && Rewritten >= Cfg.maxSites)
      break;
    if (SelectRng.range(100) >= Cfg.prob)
      continue;

    Instruction *InsertPt = getAfterAllocasInsertionPoint(Entry);
    IRBuilder<> EntryBuilder(InsertPt);
    Type *PtrTy = PointerType::getUnqual(F.getContext());

    AllocaInst *AliasSlot = EntryBuilder.CreateAlloca(
        PtrTy, nullptr, Twine(Slot.Allocation->getName()) + ".alias.slot");
    StoreInst *Init = EntryBuilder.CreateStore(Slot.Allocation, AliasSlot);
    Init->setVolatile(true);
    Init->setDebugLoc(Slot.Allocation->getDebugLoc());

    for (Instruction *Access : Slot.Accesses) {
      if (!Access->getParent())
        continue;
      IRBuilder<> B(Access);
      LoadInst *Alias = B.CreateLoad(
          PtrTy, AliasSlot, Twine(Slot.Allocation->getName()) + ".alias.ptr");
      Alias->setVolatile(true);
      Alias->setDebugLoc(Access->getDebugLoc());
      if (auto *LI = dyn_cast<LoadInst>(Access))
        LI->setOperand(0, Alias);
      else if (auto *SI = dyn_cast<StoreInst>(Access))
        SI->setOperand(1, Alias);
    }

    ++NumAliasAccessSlots;
    ++Rewritten;
  }

  if (Rewritten == 0) {
    if (Candidates.empty())
      llvm::obf::recordObfPassSkip(FOC, "aliasaccess",
                                   "no_eligible_local_allocas");
    return PreservedAnalyses::all();
  }

  return PreservedAnalyses::none();
}
