#include "llvm/Transforms/Obfuscator/IndirectCall.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Metadata.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include <cctype>
#include <cstdint>
#include <string>

using namespace llvm;

#define DEBUG_TYPE "icall"

STATISTIC(ICallConverted, "Number of direct calls converted to indirect calls");

namespace {

static bool isGeneratedHelper(const Function &F) {
  return llvm::obf::isObfGenerated(F) ||
         F.getName().starts_with("__obf_icall_") ||
         F.getName().starts_with(".obf.icall.");
}

static bool isEligibleCall(CallBase *CB) {
  if (!CB || isa<CallBrInst>(CB))
    return false;
  if (!isa<CallInst>(CB) && !isa<InvokeInst>(CB))
    return false;
  if (CB->isInlineAsm() || CB->isMustTailCall())
    return false;

  Function *Callee = CB->getCalledFunction();
  if (!Callee || Callee->isIntrinsic() || isGeneratedHelper(*Callee))
    return false;
  if (Callee->isDeclaration() || Callee->hasAvailableExternallyLinkage())
    return false;
  if (Callee->isVarArg() || CB->getFunctionType()->isVarArg() ||
      CB->getType()->isTokenTy())
    return false;

  // A PREL relocation is only safe when the linker can bind the target inside
  // this image. Interposable/preemptible symbols must remain direct calls.
  const bool LinkerLocal =
      Callee->hasLocalLinkage() ||
      Callee->getVisibility() != GlobalValue::DefaultVisibility;
  if (!LinkerLocal)
    return false;

  return true;
}

static bool parseExternalPolicy(const PassConfig &PC, bool &IncludeExternal) {
  IncludeExternal = false;
  auto It = PC.params.find("external");
  if (It == PC.params.end())
    return true;

  std::string Mode = It->second;
  for (char &Ch : Mode)
    Ch = static_cast<char>(std::tolower(static_cast<unsigned char>(Ch)));

  if (Mode == "skip" || Mode == "0" || Mode == "false")
    IncludeExternal = false;
  else if (Mode == "include" || Mode == "1" || Mode == "true")
    IncludeExternal = true;
  else
    return false;
  return true;
}

/// Build one independent encrypted relative-address cell for a single call
/// site. The cell initializer is:
///
///   encoded = (target - &cell) + key
///
/// On AArch64 ELF this is intended to lower to a link-time PREL64 relocation
/// with the key folded into the relocation addend. At runtime the call site
/// computes:
///
///   target = &cell + (volatile_load(cell) - key)
///
/// There is no pointer array, shared pool, runtime initializer, or guard.
/// Each call site owns a distinct scalar cell and a distinct key. This is
/// obfuscation, not cryptography: the relocation/key arithmetic can still be
/// recovered by a sufficiently capable static analyst.
static bool lowerCallSite(CallBase &CB, Function &Callee,
                          uint64_t Key, uint64_t SiteId) {
  Module &M = *CB.getModule();
  LLVMContext &C = M.getContext();
  const DataLayout &DL = M.getDataLayout();

  const unsigned PtrBits = DL.getPointerSizeInBits(0);
  if (!PtrBits || DL.getPointerSizeInBits(Callee.getAddressSpace()) != PtrBits ||
      DL.isNonIntegralAddressSpace(0))
    return false;

  IntegerType *IntTy = IntegerType::get(C, PtrBits);
  const uint64_t MaskedKey =
      PtrBits == 64 ? Key : (Key & ((uint64_t(1) << PtrBits) - 1));
  const uint64_t EffectiveKey =
      MaskedKey ? MaskedKey : (PtrBits == 64 ? 0xd6e8feb86659fd93ull : 0x9e3779b9u);

  std::string SlotName = ".x." + utohexstr(SiteId);
  Constant *TargetInt = ConstantExpr::getPtrToInt(&Callee, IntTy);

  // Create a unique scalar relocation cell, not an array or a shared table.
  auto *Slot = new GlobalVariable(
      M, IntTy, /*isConstant=*/true, GlobalValue::PrivateLinkage,
      ConstantInt::get(IntTy, 0), SlotName);
  Slot->setAlignment(Align(PtrBits / 8));
  Slot->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
  Slot->setDSOLocal(true);
  Slot->setMetadata("obf.icall.cell", MDNode::get(C, {}));

  Constant *SlotInt = ConstantExpr::getPtrToInt(Slot, IntTy);
  Constant *Relative = ConstantExpr::getSub(TargetInt, SlotInt);
  Constant *Encoded = ConstantExpr::getAdd(
      Relative, ConstantInt::get(IntTy, EffectiveKey));
  Slot->setInitializer(Encoded);

  IRBuilder<> B(&CB);
  LoadInst *EncodedValue = B.CreateLoad(IntTy, Slot, "icall.enc");
  EncodedValue->setVolatile(true);
  EncodedValue->setAlignment(Align(PtrBits / 8));

  Value *Unmasked = B.CreateSub(
      EncodedValue, ConstantInt::get(IntTy, EffectiveKey), "icall.rel");
  Value *Base = B.CreatePtrToInt(Slot, IntTy, "icall.base");
  Value *Address = B.CreateAdd(Base, Unmasked, "icall.addr");

  auto *CallPointerTy = cast<PointerType>(CB.getCalledOperand()->getType());
  Value *Decoded = B.CreateIntToPtr(Address, CallPointerTy, "icall.target");
  CB.setCalledOperand(Decoded);
  return true;
}

} // namespace

PreservedAnalyses IndirectCallPass::run(Function &F,
                                        FunctionAnalysisManager &AM) {
  if (F.isDeclaration() || llvm::obf::isObfGenerated(F))
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx Ctx(F, AM, "icall");
  auto PC = Ctx.OC.getPassConfig("icall");
  if (!PC || !PC->enabled)
    return PreservedAnalyses::all();

  IndirectSiteConfig Cfg =
      IndirectSiteConfig::fromPassConfig(*PC, "icall");
  if (!Cfg.validate("icall")) {
    llvm::obf::recordObfPassSkip(
        *AM.getResult<FunctionObfContextAnalysis>(F), "icall",
        "invalid_config");
    return PreservedAnalyses::all();
  }
  if (!Cfg.enable || Cfg.prob <= 0)
    return PreservedAnalyses::all();

  bool IncludeExternal = false;
  if (!parseExternalPolicy(*PC, IncludeExternal)) {
    errs() << "[icall] " << F.getName()
           << ": external must be include or skip\n";
    return PreservedAnalyses::all();
  }
  if (IncludeExternal && ObfVerbose)
    errs() << "[icall] " << F.getName()
           << ": external=include is unsupported by per-site PREL encoding; "
              "imported/preemptible targets remain direct\n";

  const DataLayout &DL = F.getParent()->getDataLayout();
  if (DL.getPointerSizeInBits(0) != 64 || DL.isNonIntegralAddressSpace(0)) {
    if (ObfVerbose)
      errs() << "[icall] " << F.getName()
             << ": per-site relative cells currently require integral 64-bit "
                "pointers\n";
    return PreservedAnalyses::all();
  }

  llvm::obf::Rng SelectRng = Ctx.R.fork("icall.site.select");
  llvm::obf::Rng KeyRng = Ctx.R.fork("icall.site.keys");
  SmallVector<CallBase *, 32> Sites;
  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      auto *CB = dyn_cast<CallBase>(&I);
      if (!isEligibleCall(CB))
        continue;
      if (SelectRng.range(100) >= static_cast<uint32_t>(Cfg.prob))
        continue;

      Sites.push_back(CB);
      if (Cfg.maxSites && Sites.size() >= Cfg.maxSites)
        break;
    }
    if (Cfg.maxSites && Sites.size() >= Cfg.maxSites)
      break;
  }

  if (Sites.empty()) {
    if (ObfVerbose)
      errs() << "[icall] " << F.getName()
             << ": no eligible local/non-preemptible calls\n";
    return PreservedAnalyses::all();
  }

  unsigned Converted = 0;
  uint64_t SiteId = 0;
  for (CallBase *CB : Sites) {
    Function *Callee = CB->getCalledFunction();
    if (!Callee)
      continue;

    uint64_t Key = KeyRng.u64();
    if (!Key)
      Key = 0xd6e8feb86659fd93ull;
    uint64_t Id = Key ^ KeyRng.u64() ^ (++SiteId * 0x9e3779b97f4a7c15ull);

    if (!lowerCallSite(*CB, *Callee, Key, Id))
      continue;

    ++Converted;
    ++ICallConverted;
  }

  if (ObfVerbose)
    errs() << "[icall] " << F.getName() << ": individually encoded "
           << Converted << " call site(s); no shared pointer table, "
              "initializer, or guard\n";

  return Converted ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
