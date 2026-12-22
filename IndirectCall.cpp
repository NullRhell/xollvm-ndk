#include "llvm/Transforms/Obfuscator/IndirectCall.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/LoopInfo.h"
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

static bool isEligibleCall(CallBase *CB, bool AllowDSOLocal) {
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

  // Keep the original CallBase only when its static call signature and
  // calling convention exactly match the direct callee. Replacing the
  // called operand must not legitimize a bitcasted ABI mismatch.
  if (CB->getFunctionType() != Callee->getFunctionType() ||
      CB->getCallingConv() != Callee->getCallingConv())
    return false;

  if (Callee->isVarArg() || CB->getFunctionType()->isVarArg() ||
      CB->getType()->isTokenTy())
    return false;

  // The relative relocation is emitted from an AS0 scalar cell. Do not try to
  // bridge function pointers in another address space through ptrtoint.
  if (Callee->getAddressSpace() != 0 ||
      CB->getCalledOperand()->getType()->getPointerAddressSpace() != 0)
    return false;

  // A PREL relocation is safe only when the linker binds the target inside
  // this image. Default-visible/preemptible symbols remain direct calls.
  return Callee->hasLocalLinkage() ||
         Callee->getVisibility() != GlobalValue::DefaultVisibility ||
         (AllowDSOLocal && Callee->isDSOLocal());
}

static bool parseExternalPolicy(const PassConfig &PC, bool &IncludeExternal) {
  IncludeExternal = false;
  auto It = PC.params.find("external");
  if (It == PC.params.end())
    return true;

  std::string Mode = It->second;
  for (char &Ch : Mode)
    Ch = static_cast<char>(std::tolower(static_cast<unsigned char>(Ch)));

  if (Mode == "skip" || Mode == "0" || Mode == "false" || Mode == "no" ||
      Mode == "off")
    IncludeExternal = false;
  else if (Mode == "include" || Mode == "1" || Mode == "true" || Mode == "yes" ||
           Mode == "on")
    IncludeExternal = true;
  else
    return false;
  return true;
}

static bool parseLoopPolicy(const PassConfig &PC, bool &AllowLoops) {
  AllowLoops = false; // Avoid adding indirect-call overhead to hot loop bodies.
  auto It = PC.params.find("loops");
  if (It == PC.params.end())
    return true;
  std::string Mode = It->second;
  for (char &Ch : Mode)
    Ch = static_cast<char>(std::tolower(static_cast<unsigned char>(Ch)));
  if (Mode == "skip" || Mode == "exclude" || Mode == "0" || Mode == "false" ||
      Mode == "no" || Mode == "off")
    return true;
  if (Mode == "include" || Mode == "allow" || Mode == "1" || Mode == "true" ||
      Mode == "yes" || Mode == "on") {
    AllowLoops = true;
    return true;
  }
  return false;
}

/// Build two independent scalar relative-address cells for one callsite.
///
/// Layer 1 (API Call Indirection):
///   outer = (inner - &outer) + keyOuter
///   inner = &outer + (volatile_load(outer) - keyOuter)
///
/// Layer 2 (icall target encoding):
///   encoded = (target - &inner) + keyInner
///   target  = &inner + (volatile_load(inner) - keyInner)
///
/// Both initializers remain constant expressions for ELF relocation. Each
/// callsite owns both cells; no pointer array, shared pool, resolver,
/// constructor, or guard is emitted.
static bool lowerCallSite(CallBase &CB, Function &Callee,
                          uint64_t KeyInner, uint64_t KeyOuter,
                          uint64_t SiteId) {
  Module &M = *CB.getModule();
  LLVMContext &C = M.getContext();
  const DataLayout &DL = M.getDataLayout();

  constexpr unsigned PtrBits = 64;
  if (DL.getPointerSizeInBits(0) != PtrBits ||
      DL.getPointerSizeInBits(Callee.getAddressSpace()) != PtrBits ||
      DL.isNonIntegralAddressSpace(0) ||
      DL.isNonIntegralAddressSpace(Callee.getAddressSpace()) ||
      Callee.getAddressSpace() != 0)
    return false;

  IntegerType *IntTy = Type::getInt64Ty(C);
  if (!KeyInner)
    KeyInner = 0xd6e8feb86659fd93ull;
  if (!KeyOuter)
    KeyOuter = 0xa0761d6478bd642full;

  const std::string Stem = utohexstr(SiteId);
  auto MakeCell = [&](StringRef Name) {
    auto *G = new GlobalVariable(
        M, IntTy, /*isConstant=*/true, GlobalValue::PrivateLinkage,
        ConstantInt::get(IntTy, 0), Name);
    G->setAlignment(Align(8));
    G->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
    G->setDSOLocal(true);
    G->setMetadata("obf.icall.cell", MDNode::get(C, {}));
    return G;
  };

  // Inner cell encodes the actual function target.
  auto *Inner = MakeCell(".x." + Stem);
  Constant *InnerInt = ConstantExpr::getPtrToInt(Inner, IntTy);
  Constant *TargetInt = ConstantExpr::getPtrToInt(&Callee, IntTy);
  Constant *InnerRelative = ConstantExpr::getSub(TargetInt, InnerInt);
  Inner->setInitializer(ConstantExpr::getAdd(
      InnerRelative, ConstantInt::get(IntTy, KeyInner)));

  // Keep the 64-bit per-callsite target key in a relocation-free read-only
  // cell instead of materializing it as an immediate in the decode sequence.
  // This is obfuscation, not key secrecy: the key remains recoverable from
  // the ELF image and must not be treated as cryptographic protection.
  auto *KeyCell = new GlobalVariable(
      M, IntTy, /*isConstant=*/true, GlobalValue::PrivateLinkage,
      ConstantInt::get(IntTy, KeyInner), ".k." + Stem);
  KeyCell->setAlignment(Align(8));
  KeyCell->setSection(".rodata");
  KeyCell->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
  KeyCell->setDSOLocal(true);
  KeyCell->setMetadata("obf.icall.cell", MDNode::get(C, {}));

  // Outer cell independently encodes the address of the inner cell.
  auto *Outer = MakeCell(".y." + Stem);
  Constant *OuterInt = ConstantExpr::getPtrToInt(Outer, IntTy);
  Constant *OuterTargetInt = ConstantExpr::getPtrToInt(Inner, IntTy);
  Constant *OuterRelative =
      ConstantExpr::getSub(OuterTargetInt, OuterInt);
  Outer->setInitializer(ConstantExpr::getAdd(
      OuterRelative, ConstantInt::get(IntTy, KeyOuter)));

  IRBuilder<> B(&CB);

  // First indirection: decode the private inner-cell address.
  LoadInst *OuterEncoded = B.CreateLoad(IntTy, Outer, "icall.api.enc");
  OuterEncoded->setVolatile(true);
  OuterEncoded->setAlignment(Align(8));
  Value *OuterRelativeValue = B.CreateSub(
      OuterEncoded, ConstantInt::get(IntTy, KeyOuter), "icall.api.rel");
  Value *OuterBase = B.CreatePtrToInt(Outer, IntTy, "icall.api.base");
  Value *InnerAddress = B.CreateAdd(
      OuterBase, OuterRelativeValue, "icall.api.addr");
  Value *InnerPointer = B.CreateIntToPtr(
      InnerAddress, PointerType::getUnqual(IntTy), "icall.api.cell");

  // Second indirection: decode the actual call target.
  LoadInst *InnerEncoded = B.CreateLoad(IntTy, InnerPointer, "icall.enc");
  InnerEncoded->setVolatile(true);
  InnerEncoded->setAlignment(Align(8));
  LoadInst *TargetKey = B.CreateLoad(IntTy, KeyCell, "icall.key");
  TargetKey->setVolatile(true);
  TargetKey->setAlignment(Align(8));
  Value *InnerRelativeValue = B.CreateSub(
      InnerEncoded, TargetKey, "icall.rel");
  Value *InnerBase = B.CreatePtrToInt(
      InnerPointer, IntTy, "icall.base");
  Value *TargetAddress = B.CreateAdd(
      InnerBase, InnerRelativeValue, "icall.addr");

  auto *CallPointerTy = cast<PointerType>(CB.getCalledOperand()->getType());
  Value *Decoded = B.CreateIntToPtr(
      TargetAddress, CallPointerTy, "icall.target");

  // Preserve the original CallBase, ABI attributes, bundles, metadata,
  // calling convention, and Invoke normal/unwind edges.
  CB.setCalledOperand(Decoded);
  return true;
}

} // namespace

PreservedAnalyses IndirectCallPass::run(Function &F,
                                        FunctionAnalysisManager &AM) {
  if (F.isDeclaration() || llvm::obf::isObfGenerated(F) ||
      F.hasFnAttribute(Attribute::Naked))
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

  bool AllowDSOLocal = false;
  if (auto It = PC->params.find("local"); It != PC->params.end()) {
    std::string Mode = It->second;
    for (char &Ch : Mode)
      Ch = static_cast<char>(std::tolower(static_cast<unsigned char>(Ch)));
    if (Mode == "1" || Mode == "true" || Mode == "yes" || Mode == "on")
      AllowDSOLocal = true;
    else if (Mode != "0" && Mode != "false" && Mode != "no" && Mode != "off") {
      errs() << "[icall] " << F.getName()
             << ": local must be true or false\n";
      return PreservedAnalyses::all();
    }
  }

  bool IncludeExternal = false;
  if (!parseExternalPolicy(*PC, IncludeExternal)) {
    errs() << "[icall] " << F.getName()
           << ": external must be include or skip\n";
    return PreservedAnalyses::all();
  }
  if (IncludeExternal)
    errs() << "[icall] " << F.getName()
           << ": external=include is advisory only; "
              "imports and preemptible targets remain direct\n";

  if (PC->params.count("mode") || PC->params.count("cache")) {
    if (ObfVerbose)
      errs() << "[icall] " << F.getName()
             << ": legacy mode/cache parameters are ignored; "
                "the current backend is always the per-callsite dual layer\n";
  }

  bool AllowLoops = false;
  if (!parseLoopPolicy(*PC, AllowLoops)) {
    errs() << "[icall] " << F.getName()
           << ": loops must be skip or include\n";
    return PreservedAnalyses::all();
  }

  const DataLayout &DL = F.getParent()->getDataLayout();
  Triple TT(F.getParent()->getTargetTriple());
  if (!TT.isOSBinFormatELF()) {
    if (ObfVerbose)
      errs() << "[icall] " << F.getName()
             << ": relative-address cells require an ELF target\n";
    return PreservedAnalyses::all();
  }
  if (DL.getPointerSizeInBits(0) != 64 || DL.isNonIntegralAddressSpace(0)) {
    if (ObfVerbose)
      errs() << "[icall] " << F.getName()
             << ": relative cells require integral 64-bit pointers\n";
    return PreservedAnalyses::all();
  }

  LoopInfo &LI = AM.getResult<LoopAnalysis>(F);
  llvm::obf::Rng SelectRng = Ctx.R.fork("icall.site.select");
  llvm::obf::Rng KeyRng = Ctx.R.fork("icall.site.keys");
  SmallVector<CallBase *, 32> Sites;

  for (BasicBlock &BB : F) {
    if (!AllowLoops && LI.getLoopFor(&BB))
      continue;
    for (Instruction &I : BB) {
      auto *CB = dyn_cast<CallBase>(&I);
      if (!isEligibleCall(CB, AllowDSOLocal))
        continue;
      if (SelectRng.range(100) >= static_cast<uint32_t>(Cfg.prob))
        continue;

      Sites.push_back(CB);
      // maxSites is the per-function cell/bloat budget. Zero means unlimited.
      if (Cfg.maxSites && Sites.size() >= Cfg.maxSites)
        break;
    }
    if (Cfg.maxSites && Sites.size() >= Cfg.maxSites)
      break;
  }

  if (Sites.empty()) {
    if (ObfVerbose)
      errs() << "[icall] " << F.getName()
             << ": no eligible non-loop local/non-preemptible calls\n";
    return PreservedAnalyses::all();
  }

  unsigned Converted = 0;
  uint64_t SiteId = 0;
  for (CallBase *CB : Sites) {
    Function *Callee = CB->getCalledFunction();
    if (!Callee)
      continue;

    uint64_t KeyInner = KeyRng.u64();
    uint64_t KeyOuter = KeyRng.u64();
    if (!KeyInner)
      KeyInner = 0xd6e8feb86659fd93ull;
    if (!KeyOuter)
      KeyOuter = 0xa0761d6478bd642full;
    uint64_t Id = KeyInner ^ KeyOuter ^
                  (++SiteId * 0x9e3779b97f4a7c15ull);

    if (!lowerCallSite(*CB, *Callee, KeyInner, KeyOuter, Id))
      continue;

    ++Converted;
    ++ICallConverted;
  }

  if (ObfVerbose)
    errs() << "[icall] " << F.getName() << ": double-layer encoded "
           << Converted << " call site(s); loops="
           << (AllowLoops ? "include" : "skip")
           << ", maxSites=" << Cfg.maxSites
           << ", API-call indirection + icall target layer; no shared table, constructor, or guard\n";

  return Converted ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
