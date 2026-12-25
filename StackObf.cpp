#include "llvm/Transforms/Obfuscator/StackObf.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/TargetCompat.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include <algorithm>

using namespace llvm;

#define DEBUG_TYPE "stackobf"

STATISTIC(StackObfFns, "Functions rewritten by stackobf");
STATISTIC(StackObfScattered, "Allocas relocated into the stackobf arena");

namespace {

static bool skipFunction(const Function &F) {
  if (F.isDeclaration() || F.empty())
    return true;
  if (F.hasFnAttribute(Attribute::Naked))
    return true;
  if (F.hasAvailableExternallyLinkage())
    return true;
  if (llvm::obf::isObfGenerated(F))
    return true;
  StringRef N = F.getName();
  if (N.starts_with(".obf.") && !N.starts_with(".obf.impl."))
    return true;
  if (N.starts_with("__strenc") || N.starts_with("__obf_") ||
      N.starts_with("__vm_") || N.starts_with("adec."))
    return true;
  return false;
}

static bool isCoroIntrinsic(Intrinsic::ID Id) {
  switch (Id) {
  case Intrinsic::coro_alloc:
  case Intrinsic::coro_begin:
  case Intrinsic::coro_free:
  case Intrinsic::coro_end:
  case Intrinsic::coro_frame:
  case Intrinsic::coro_size:
  case Intrinsic::coro_align:
  case Intrinsic::coro_suspend:
  case Intrinsic::coro_save:
  case Intrinsic::coro_resume:
  case Intrinsic::coro_destroy:
  case Intrinsic::coro_promise:
  case Intrinsic::coro_done:
  case Intrinsic::coro_noop:
  case Intrinsic::coro_id:
    return true;
  default:
    return false;
  }
}

static bool isGcIntrinsic(Intrinsic::ID Id) {
  switch (Id) {
  case Intrinsic::gcroot:
  case Intrinsic::gcread:
  case Intrinsic::gcwrite:
    return true;
  default:
    return false;
  }
}

static bool isLifetimeIntrinsic(Intrinsic::ID Id) {
  return Id == Intrinsic::lifetime_start || Id == Intrinsic::lifetime_end;
}

static bool functionHasUnsafeShape(Function &F, bool &HasVa, bool &HasCoro,
                                   bool &HasStackSave) {
  HasVa = false;
  HasCoro = false;
  HasStackSave = false;
  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      auto *II = dyn_cast<IntrinsicInst>(&I);
      if (!II)
        continue;
      Intrinsic::ID Id = II->getIntrinsicID();
      if (Id == Intrinsic::vastart || Id == Intrinsic::vaend ||
          Id == Intrinsic::vacopy)
        HasVa = true;
      if (isCoroIntrinsic(Id))
        HasCoro = true;
      if (Id == Intrinsic::stacksave || Id == Intrinsic::stackrestore)
        HasStackSave = true;
    }
  }
  return HasVa || HasCoro || HasStackSave;
}

static bool allocaHasUnsafeUse(AllocaInst &AI, bool &HasLifetime) {
  HasLifetime = false;
  SmallVector<User *, 8> Work(AI.users());
  SmallPtrSet<User *, 16> Seen;
  while (!Work.empty()) {
    User *U = Work.pop_back_val();
    if (!Seen.insert(U).second)
      continue;
    if (auto *II = dyn_cast<IntrinsicInst>(U)) {
      Intrinsic::ID Id = II->getIntrinsicID();
      if (isLifetimeIntrinsic(Id)) {
        HasLifetime = true;
        continue;
      }
      if (isCoroIntrinsic(Id) || isGcIntrinsic(Id) ||
          Id == Intrinsic::vastart || Id == Intrinsic::vaend ||
          Id == Intrinsic::vacopy)
        return true;
    }
    if (auto *BC = dyn_cast<BitCastInst>(U)) {
      for (User *BU : BC->users())
        Work.push_back(BU);
    }
  }
  return false;
}

static bool eligibleAlloca(AllocaInst &AI) {
  if (!AI.isStaticAlloca() || AI.getAddressSpace() != 0)
    return false;
  if (AI.isUsedWithInAlloca() || AI.isSwiftError())
    return false;
  if (AI.getParent() && AI.getParent()->isEHPad())
    return false;
  Type *Ty = AI.getAllocatedType();
  if (!Ty || !Ty->isSized())
    return false;
  if (llvm::obf::hasObfInstTagPrefix(AI, "stackobf") ||
      AI.getName().starts_with("stackobf."))
    return false;
  bool HasLifetime = false;
  if (allocaHasUnsafeUse(AI, HasLifetime))
    return false;
  return true;
}

static uint64_t alignUp(uint64_t V, uint64_t A) {
  return (V + (A - 1)) & ~(A - 1);
}

static Value *opaqueAdd(IRBuilder<> &B, AllocaInst *Anchor, uint64_t Imm,
                        llvm::obf::Rng &R, StringRef Tag) {
  Value *Z = llvm::obf::makeRuntimeZero(B, Anchor, 64, R, Tag);
  return B.CreateAdd(Z, ConstantInt::get(B.getInt64Ty(), Imm),
                     Twine(Tag) + ".imm");
}

static AllocaInst *createAnchor(Function &F, llvm::obf::Rng &R) {
  IRBuilder<> B(llvm::obf::getAllocaIP(F));
  auto *Slot = B.CreateAlloca(B.getInt32Ty(), nullptr, "stackobf.anchor");
  llvm::obf::tagObfInst(*Slot, "stackobf.anchor");
  Slot->setAlignment(Align(4));
  uint32_t Seed = R.u32();
  if (Seed == 0)
    Seed = 0xA5C3E179u;
  StoreInst *St = B.CreateStore(ConstantInt::get(B.getInt32Ty(), Seed), Slot);
  St->setVolatile(true);
  return Slot;
}

static bool emitSpAdjust(IRBuilder<> &B, const Triple &TT, Value *Off,
                         bool Subtract) {
  std::string Asm;
  const char *Constraints = "r,~{memory}";
  if (TT.isAArch64()) {
    Asm = Subtract ? "sub sp, sp, $0" : "add sp, sp, $0";
  } else if (TT.getArch() == Triple::x86_64) {
    Asm = Subtract ? "subq $0, %rsp" : "addq $0, %rsp";
  } else {
    return false;
  }
  FunctionType *FTy =
      FunctionType::get(B.getVoidTy(), {Off->getType()}, false);
  InlineAsm *IA = InlineAsm::get(FTy, Asm, Constraints, /*hasSideEffects=*/true);
  CallInst *CI = B.CreateCall(IA, {Off});
  CI->setDoesNotThrow();
  return true;
}

static bool canPerturbSp(Function &F, FunctionObfContext &FOC,
                         const Triple &TT) {
  if (!TT.isAArch64() && TT.getArch() != Triple::x86_64)
    return false;
  if (F.hasPersonalityFn())
    return false;
  if (FOC.HasEHPad || FOC.HasInvoke || FOC.HasMustTail || FOC.HasCallBr ||
      FOC.HasInlineAsm)
    return false;
  if (F.hasFnAttribute(Attribute::ReturnsTwice))
    return false;
  return true;
}

static void stripLifetimeUsers(AllocaInst &AI) {
  SmallVector<Instruction *, 8> Dead;
  SmallVector<User *, 8> Work(AI.users());
  SmallPtrSet<User *, 16> Seen;
  while (!Work.empty()) {
    User *U = Work.pop_back_val();
    if (!Seen.insert(U).second)
      continue;
    if (auto *II = dyn_cast<IntrinsicInst>(U)) {
      if (isLifetimeIntrinsic(II->getIntrinsicID()))
        Dead.push_back(II);
      continue;
    }
    if (auto *BC = dyn_cast<BitCastInst>(U)) {
      for (User *BU : BC->users())
        Work.push_back(BU);
    }
  }
  for (Instruction *I : Dead) {
    if (I->getParent())
      I->eraseFromParent();
  }
}

} // namespace

PreservedAnalyses StackObfPass::run(Function &F, FunctionAnalysisManager &AM) {
  if (skipFunction(F))
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx PassCtx(F, AM, "stackobf");
  auto PC = PassCtx.OC.getPassConfig("stackobf");
  if (!PC)
    return PreservedAnalyses::all();

  StackObfConfig Cfg = StackObfConfig::fromPassConfig(*PC);
  if (!Cfg.validate() || !Cfg.enable)
    return PreservedAnalyses::all();

  auto &FOC = *AM.getResult<FunctionObfContextAnalysis>(F);
  if (FOC.HasMustTail || FOC.HasCallBr) {
    llvm::obf::recordObfPassSkip(FOC, "stackobf", "unsupported_function_shape");
    return PreservedAnalyses::all();
  }

  bool HasVa = false, HasCoro = false, HasStackSave = false;
  functionHasUnsafeShape(F, HasVa, HasCoro, HasStackSave);
  if (HasCoro) {
    llvm::obf::recordObfPassSkip(FOC, "stackobf", "coro");
    return PreservedAnalyses::all();
  }
  if (HasVa) {
    llvm::obf::recordObfPassSkip(FOC, "stackobf", "va_start");
    return PreservedAnalyses::all();
  }
  if (HasStackSave) {
    llvm::obf::recordObfPassSkip(FOC, "stackobf", "stacksave");
    return PreservedAnalyses::all();
  }
  for (Argument &Arg : F.args()) {
    if (Arg.hasSwiftSelfAttr() || Arg.hasSwiftErrorAttr()) {
      llvm::obf::recordObfPassSkip(FOC, "stackobf", "swift");
      return PreservedAnalyses::all();
    }
  }

  llvm::obf::Rng SelectRng = PassCtx.R.fork("select");
  if (SelectRng.range(100) >= (unsigned)Cfg.prob)
    return PreservedAnalyses::all();

  Module &M = *F.getParent();
  const DataLayout &DL = M.getDataLayout();
  Triple TT(M.getTargetTriple());
  llvm::obf::TargetInfo TI = llvm::obf::TargetInfo::fromModule(M);

  SmallVector<AllocaInst *, 16> Candidates;
  for (Instruction &I : F.getEntryBlock()) {
    auto *AI = dyn_cast<AllocaInst>(&I);
    if (!AI)
      continue;
    if (eligibleAlloca(*AI))
      Candidates.push_back(AI);
  }

  llvm::obf::Rng LayoutRng = PassCtx.R.fork("layout");
  llvm::obf::Rng OpaqueRng = PassCtx.R.fork("opaque");
  llvm::obf::Rng DecoyRng = PassCtx.R.fork("decoy");

  AllocaInst *Anchor = createAnchor(F, OpaqueRng);

  // The scatter loop below aligns each candidate's *offset* into the arena
  // to max(16, its own required alignment) -- but that only yields a truly
  // aligned address if the arena's own base is at least as aligned. A fixed
  // 16-byte arena alignment with a candidate requiring e.g. 32-byte
  // alignment (a SIMD/vector local, or one with an explicit `alignas`)
  // silently produces an under-aligned address: faulting vector loads/
  // stores, or silently wrong codegen on strict-alignment paths.
  uint64_t ArenaAlign = 16;
  for (AllocaInst *AI : Candidates)
    ArenaAlign = std::max<uint64_t>(ArenaAlign, AI->getAlign().value());

  IRBuilder<> EntryB(llvm::obf::getAllocaIP(F));
  ArrayType *ArenaTy = ArrayType::get(EntryB.getInt8Ty(), Cfg.frameSize);
  AllocaInst *Arena =
      EntryB.CreateAlloca(ArenaTy, nullptr, "stackobf.arena");
  llvm::obf::tagObfInst(*Arena, "stackobf.arena");
  Arena->setAlignment(Align(ArenaAlign));

  AllocaInst *Dyn = nullptr;
  if (Cfg.dynamicShift) {
    uint64_t DynBytes = 16ull * (1ull + OpaqueRng.range(16)); // 16..256
    IRBuilder<> DynB(llvm::obf::getAllocaIP(F));
    Value *OpaqueSize =
        opaqueAdd(DynB, Anchor, DynBytes, OpaqueRng, "stackobf.dyn");
    Dyn = DynB.CreateAlloca(DynB.getInt8Ty(), OpaqueSize, "stackobf.dyn");
    llvm::obf::tagObfInst(*Dyn, "stackobf.dyn");
    Dyn->setAlignment(Align(16));
    StoreInst *Keep = DynB.CreateStore(ConstantInt::get(DynB.getInt8Ty(), 0), Dyn);
    Keep->setVolatile(true);
  }

  if (Cfg.dynamicShift || Cfg.spPerturb)
    F.addFnAttr("frame-pointer", "all");

  AllocaInst *OffSlot = nullptr;
  if (Cfg.spPerturb && canPerturbSp(F, FOC, TT)) {
    IRBuilder<> OffB(llvm::obf::getAllocaIP(F));
    OffSlot = OffB.CreateAlloca(OffB.getInt64Ty(), nullptr, "stackobf.spoff");
    llvm::obf::tagObfInst(*OffSlot, "stackobf.spoff");
    OffSlot->setAlignment(Align(8));
  }

  SmallVector<uint64_t, 16> UsedOff;
  SmallVector<uint64_t, 16> UsedSize;
  if (Cfg.scatter && !Candidates.empty()) {
    for (unsigned I = Candidates.size(); I > 1; --I) {
      unsigned J = LayoutRng.range(I);
      std::swap(Candidates[I - 1], Candidates[J]);
    }

    uint64_t Cursor = 0;
    for (AllocaInst *AI : Candidates) {
      Type *Ty = AI->getAllocatedType();
      uint64_t Count = 1;
      if (auto *CI = dyn_cast<ConstantInt>(AI->getArraySize()))
        Count = CI->getZExtValue();
      if (Count == 0)
        continue;
      uint64_t Elem = DL.getTypeAllocSize(Ty);
      uint64_t Bytes = Elem * Count;
      uint64_t Align = std::max<uint64_t>(16, AI->getAlign().value());
      Cursor = alignUp(Cursor, Align);
      if (Cursor + Bytes > Cfg.frameSize)
        continue;

      IRBuilder<> SlotB(llvm::obf::getAllocaIP(F));
      Value *OpaqueOff =
          opaqueAdd(SlotB, Anchor, Cursor, OpaqueRng, "stackobf.off");
      Value *Slot = SlotB.CreateGEP(SlotB.getInt8Ty(), Arena, OpaqueOff,
                                    AI->getName() + ".stackobf");

      stripLifetimeUsers(*AI);
      AI->replaceAllUsesWith(Slot);
      if (AI->use_empty())
        AI->eraseFromParent();

      UsedOff.push_back(Cursor);
      UsedSize.push_back(alignUp(Bytes, 16));
      Cursor += alignUp(Bytes, 16);
      ++StackObfScattered;
    }
  }

  if (Cfg.decoys > 0) {
    uint64_t Cursor = 0;
    unsigned Planted = 0;
    IRBuilder<> DecoyB(llvm::obf::getAllocaIP(F));
    while (Planted < Cfg.decoys && Cursor + 16 <= Cfg.frameSize) {
      bool Occupied = false;
      for (unsigned I = 0; I < UsedOff.size(); ++I) {
        if (Cursor >= UsedOff[I] && Cursor < UsedOff[I] + UsedSize[I]) {
          Occupied = true;
          Cursor = UsedOff[I] + UsedSize[I];
          break;
        }
      }
      if (Occupied)
        continue;
      Value *OpaqueOff =
          opaqueAdd(DecoyB, Anchor, Cursor, OpaqueRng, "stackobf.decoy");
      Value *Slot =
          DecoyB.CreateGEP(DecoyB.getInt8Ty(), Arena, OpaqueOff, "stackobf.slot");
      uint64_t Junk = ((uint64_t)DecoyRng.u32() << 32) | DecoyRng.u32();
      StoreInst *St =
          DecoyB.CreateStore(ConstantInt::get(DecoyB.getInt64Ty(), Junk), Slot);
      St->setVolatile(true);
      St->setAlignment(Align(8));
      Cursor += 16;
      ++Planted;
    }
  }

  bool Perturbed = false;
  if (Cfg.spPerturb && canPerturbSp(F, FOC, TT)) {
    uint64_t Perturb = 0x1000;
    IRBuilder<> SpB(llvm::obf::getAllocaIP(F));
    Value *OpaqueOff =
        opaqueAdd(SpB, Anchor, Perturb, OpaqueRng, "stackobf.sp");
    // Keep the runtime value 16-byte aligned even after MBA noise.
    OpaqueOff = SpB.CreateAnd(OpaqueOff, ConstantInt::get(SpB.getInt64Ty(), ~15ull),
                              "stackobf.sp.align");
    if (OffSlot && emitSpAdjust(SpB, TT, OpaqueOff, /*Subtract=*/true)) {
      StoreInst *Save = SpB.CreateStore(OpaqueOff, OffSlot);
      Save->setVolatile(true);

      SmallVector<ReturnInst *, 8> Rets;
      for (BasicBlock &BB : F)
        if (auto *RI = dyn_cast<ReturnInst>(BB.getTerminator()))
          Rets.push_back(RI);
      for (ReturnInst *RI : Rets) {
        IRBuilder<> RB(RI);
        LoadInst *Reload = RB.CreateLoad(RB.getInt64Ty(), OffSlot, "stackobf.sp.reload");
        Reload->setVolatile(true);
        emitSpAdjust(RB, TT, Reload, /*Subtract=*/false);
      }
      F.addFnAttr("frame-pointer", "all");
      if (TI.IsX86_64)
        F.addFnAttr(Attribute::NoRedZone);
      Perturbed = true;
    }
  }

  (void)Dyn;
  (void)Perturbed;
  ++StackObfFns;
  return PreservedAnalyses::none();
}
