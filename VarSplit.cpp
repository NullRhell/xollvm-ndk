#include "llvm/Transforms/Obfuscator/VarSplit.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

using namespace llvm;

#define DEBUG_TYPE "varsplit"

STATISTIC(VarSplitSlots, "Local integer allocas split into encoded shares");

namespace {

struct LocalIntSlot {
  AllocaInst *Allocation = nullptr;
  SmallVector<Instruction *, 8> Accesses;
};

static bool skipFunction(const Function &F) {
  if (F.isDeclaration() || F.empty())
    return true;
  if (F.hasFnAttribute(Attribute::Naked))
    return true;
  if (llvm::obf::isObfGenerated(F))
    return true;
  StringRef N = F.getName();
  if (N.starts_with(".obf.") && !N.starts_with(".obf.impl."))
    return true;
  return false;
}

static bool isSupportedAccess(Instruction &I, AllocaInst &AI) {
  if (auto *LI = dyn_cast<LoadInst>(&I))
    return LI->getPointerOperand() == &AI && !LI->isVolatile() &&
           !LI->isAtomic();
  if (auto *SI = dyn_cast<StoreInst>(&I))
    return SI->getPointerOperand() == &AI && !SI->isVolatile() &&
           !SI->isAtomic() && SI->getValueOperand() != &AI;
  return false;
}

static bool collectLocalIntSlot(AllocaInst &AI, LocalIntSlot &Slot) {
  if (!AI.isStaticAlloca() || AI.getAddressSpace() != 0)
    return false;
  Type *Ty = AI.getAllocatedType();
  if (!Ty->isIntegerTy(32) && !Ty->isIntegerTy(64))
    return false;
  auto *Count = dyn_cast<ConstantInt>(AI.getArraySize());
  if (!Count || !Count->isOne())
    return false;
  if (llvm::obf::hasObfInstTag(AI) || AI.getName().starts_with("fla.") ||
      AI.getName().starts_with("strenc.") || AI.getName().starts_with("obf.") ||
      AI.getName().starts_with(".obf."))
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

static Instruction *afterAllocas(BasicBlock &Entry) {
  for (Instruction &I : Entry) {
    if (isa<PHINode>(I) || isa<AllocaInst>(I) || I.isDebugOrPseudoInst())
      continue;
    return &I;
  }
  return Entry.getTerminator();
}

static Value *encodeShare(IRBuilder<> &B, Value *V, Value *Mask, unsigned Level) {
  if (Level >= 2) {
    // Additive share: shareA = V - Mask, reconstructed as shareA + Mask.
    return B.CreateSub(V, Mask, "varsplit.share");
  }
  return B.CreateXor(V, Mask, "varsplit.share");
}

static Value *decodeShare(IRBuilder<> &B, Value *Share, Value *Mask,
                          unsigned Level) {
  if (Level >= 2)
    return B.CreateAdd(Share, Mask, "varsplit.val");
  return B.CreateXor(Share, Mask, "varsplit.val");
}

} // namespace

PreservedAnalyses VarSplitPass::run(Function &F, FunctionAnalysisManager &AM) {
  if (skipFunction(F))
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx PassCtx(F, AM, "varsplit");
  auto PC = PassCtx.OC.getPassConfig("varsplit");
  if (!PC)
    return PreservedAnalyses::all();

  VarSplitConfig Cfg = VarSplitConfig::fromPassConfig(*PC);
  if (!Cfg.validate() || !Cfg.enable)
    return PreservedAnalyses::all();

  auto &FOC = *AM.getResult<FunctionObfContextAnalysis>(F);
  if (F.hasFnAttribute(Attribute::ReturnsTwice) || FOC.HasEHPad ||
      FOC.HasCallBr || FOC.HasMustTail) {
    llvm::obf::recordObfPassSkip(FOC, "varsplit", "unsupported_function_shape");
    return PreservedAnalyses::all();
  }

  SmallVector<LocalIntSlot, 16> Candidates;
  for (Instruction &I : F.getEntryBlock()) {
    auto *AI = dyn_cast<AllocaInst>(&I);
    if (!AI)
      continue;
    LocalIntSlot Slot;
    if (collectLocalIntSlot(*AI, Slot))
      Candidates.push_back(std::move(Slot));
  }

  llvm::obf::Rng SelectRng = PassCtx.R.fork("select");
  llvm::obf::Rng MaskRng = PassCtx.R.fork("mask");
  unsigned Rewritten = 0;

  for (LocalIntSlot &Slot : Candidates) {
    if (SelectRng.range(100) >= (unsigned)Cfg.prob)
      continue;

    Type *Ty = Slot.Allocation->getAllocatedType();
    IRBuilder<> EntryB(afterAllocas(F.getEntryBlock()));
    AllocaInst *ShareA =
        EntryB.CreateAlloca(Ty, nullptr, Slot.Allocation->getName() + ".vs.a");
    AllocaInst *ShareB =
        EntryB.CreateAlloca(Ty, nullptr, Slot.Allocation->getName() + ".vs.b");
    llvm::obf::tagObfInst(*ShareA, "obf.vs.a");
    llvm::obf::tagObfInst(*ShareB, "obf.vs.b");
    ShareA->setAlignment(Slot.Allocation->getAlign());
    ShareB->setAlignment(Slot.Allocation->getAlign());

    uint64_t Seed = MaskRng.u32();
    if (Ty->isIntegerTy(64))
      Seed |= (uint64_t)MaskRng.u32() << 32;
    if (Seed == 0)
      Seed = 0x9E3779B97F4A7C15ULL;
    Value *InitMask = ConstantInt::get(Ty, Seed);
    EntryB.CreateStore(ConstantInt::get(Ty, 0), ShareA);
    EntryB.CreateStore(InitMask, ShareB);

    for (Instruction *Access : Slot.Accesses) {
      if (!Access->getParent())
        continue;
      IRBuilder<> B(Access);
      LoadInst *MaskL = B.CreateLoad(Ty, ShareB, "varsplit.mask");
      MaskL->setVolatile(true);
      if (auto *SI = dyn_cast<StoreInst>(Access)) {
        Value *V = SI->getValueOperand();
        uint64_t Next = MaskRng.u32();
        if (Ty->isIntegerTy(64))
          Next |= (uint64_t)MaskRng.u32() << 32;
        if (Next == 0)
          Next = Seed ^ 0xD1B54A32D192ED03ULL;
        Value *NewMask = ConstantInt::get(Ty, Next);
        // Mix the previous mask so consecutive stores do not reuse a
        // compile-time constant that a trivial folder can invert.
        NewMask = B.CreateXor(NewMask, MaskL, "varsplit.mask.next");
        StoreInst *SB = B.CreateStore(NewMask, ShareB);
        SB->setVolatile(true);
        StoreInst *SA = B.CreateStore(encodeShare(B, V, NewMask, Cfg.level),
                                      ShareA);
        SA->setVolatile(true);
        SI->eraseFromParent();
      } else if (auto *LI = dyn_cast<LoadInst>(Access)) {
        LoadInst *SA = B.CreateLoad(Ty, ShareA, "varsplit.a");
        SA->setVolatile(true);
        Value *Decoded = decodeShare(B, SA, MaskL, Cfg.level);
        LI->replaceAllUsesWith(Decoded);
        LI->eraseFromParent();
      }
    }

    if (Slot.Allocation->use_empty())
      Slot.Allocation->eraseFromParent();

    ++VarSplitSlots;
    ++Rewritten;
  }

  if (Rewritten == 0) {
    llvm::obf::recordObfPassSkip(FOC, "varsplit", "no_eligible_local_allocas");
    return PreservedAnalyses::all();
  }
  return PreservedAnalyses::none();
}
