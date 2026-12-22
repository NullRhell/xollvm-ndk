#include "llvm/Transforms/Obfuscator/ExportStub.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Twine.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DebugLoc.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/ObfuscationAnnotationAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Rng.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include <string>

using namespace llvm;

#define DEBUG_TYPE "exportstub"

STATISTIC(ExportStubFunctions, "Functions rewritten as export forwarding stubs");

namespace {

constexpr const char *StubbedAttr = "obf-export-stub";
constexpr const char *ImplAttr = "obf-export-impl";

static bool isExportedDefinition(const Function &F) {
  return !F.isDeclaration() && F.hasExternalLinkage() &&
         F.hasDefaultVisibility();
}

static bool alreadyStubbed(const Function &F) {
  return F.hasFnAttribute(StubbedAttr) || F.hasFnAttribute(ImplAttr);
}

static bool hasUnsafeParamAttrs(const Function &F) {
  const AttributeList &AL = F.getAttributes();
  for (unsigned I = 0, E = F.arg_size(); I != E; ++I) {
    AttributeSet AS = AL.getParamAttrs(I);
    if (AS.hasAttribute(Attribute::InAlloca) ||
        AS.hasAttribute(Attribute::Preallocated) ||
        AS.hasAttribute(Attribute::SwiftError) ||
        AS.hasAttribute(Attribute::SwiftSelf) ||
        AS.hasAttribute(Attribute::SwiftAsync))
      return true;
  }
  return false;
}

static bool hasBlockAddress(const Function &F) {
  for (const BasicBlock &BB : F)
    if (BlockAddress::lookup(const_cast<BasicBlock *>(&BB)))
      return true;
  return false;
}

static bool isFrameSensitiveName(StringRef Name) {
  return Name.starts_with("llvm.coro.") ||
         Name.starts_with("llvm.experimental.coro.") ||
         Name.starts_with("llvm.localescape") ||
         Name.starts_with("llvm.localrecover");
}

static bool hasCoroutineOrSwiftErrorIR(const Function &F) {
  if (F.isPresplitCoroutine())
    return true;
  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      const auto *CB = dyn_cast<CallBase>(&I);
      if (!CB)
        continue;
      if (const Function *Callee = CB->getCalledFunction())
        if (isFrameSensitiveName(Callee->getName()))
          return true;
      for (unsigned A = 0; A < CB->arg_size(); ++A) {
        if (CB->paramHasAttr(A, Attribute::SwiftError) ||
            CB->paramHasAttr(A, Attribute::InAlloca) ||
            CB->paramHasAttr(A, Attribute::Preallocated))
          return true;
      }
    }
  }
  return false;
}

static const char *skipReason(const Function &F, const ExportStubConfig &Cfg) {
  if (F.isDeclaration())
    return "declaration";
  if (F.empty())
    return "empty";
  if (alreadyStubbed(F))
    return "already_stubbed";
  if (F.isIntrinsic())
    return "intrinsic";
  if (F.isVarArg())
    return "vararg";
  if (F.hasFnAttribute(Attribute::Naked))
    return "naked";
  if (F.hasAvailableExternallyLinkage())
    return "available_externally";
  if (llvm::obf::isObfGenerated(F))
    return "obf_generated";
  if (F.hasComdat())
    return "comdat";
  if (F.hasPrefixData() || F.hasPrologueData())
    return "prefix_or_prologue";
  if (hasUnsafeParamAttrs(F))
    return "unsafe_param_attrs";
  if (hasBlockAddress(F))
    return "blockaddress";
  if (hasCoroutineOrSwiftErrorIR(F))
    return "coro_or_swift";
  if (Cfg.exportedOnly && !isExportedDefinition(F))
    return "not_exported";
  return nullptr;
}

static std::string makeImplName(Module &M, const Function &F, uint64_t Seed) {
  uint64_t H = llvm::obf::mix64(Seed ^ llvm::obf::fnv1a64(F.getName()) ^
                                0xC6A4A7935BD1E995ull);
  std::string Base;
  raw_string_ostream OS(Base);
  OS << ".obf.impl." << format_hex_no_prefix(H, 16);
  OS.flush();
  std::string Name = Base;
  unsigned Suffix = 0;
  while (M.getNamedValue(Name))
    Name = Base + "." + std::to_string(++Suffix);
  return Name;
}

static AttributeList callSiteAttrs(LLVMContext &Ctx, const Function &F) {
  const AttributeList &AL = F.getAttributes();
  SmallVector<AttributeSet, 8> Params;
  Params.reserve(F.arg_size());
  for (unsigned I = 0, E = F.arg_size(); I != E; ++I)
    Params.push_back(AL.getParamAttrs(I));
  // Keep ABI parameter/return attributes (sret, byval, signext, ...).
  // Function-level attributes stay on F and ImplF, not on the call.
  return AttributeList::get(Ctx, AttributeSet(), AL.getRetAttrs(), Params);
}

static void stripInlineAttrs(Function &F) {
  F.removeFnAttr(Attribute::AlwaysInline);
  F.removeFnAttr(Attribute::InlineHint);
}

static void propagateConfig(ObfuscationAnnotationCache *Cache, Function &Stub,
                            Function &Impl, const ObfuscationConfig &Orig,
                            const ExportStubConfig &Cfg) {
  if (!Cache)
    return;

  ObfuscationConfig ImplCfg = Orig;
  // Never re-run stub on the extracted body.
  llvm::erase_if(ImplCfg.passes, [](const PassConfig &PC) {
    return PC.passName == "stub";
  });

  auto ensureICall = [](ObfuscationConfig &OC) {
    if (OC.isPassEnabled("icall"))
      return;
    PassConfig PC;
    PC.passName = "icall";
    PC.enabled = true;
    OC.passes.push_back(std::move(PC));
  };
  if (Cfg.composeICall)
    ensureICall(ImplCfg);

  Cache->PerFunction[&Impl] = ImplCfg;

  // The stub is two instructions. Keep icall so the forward call can be
  // hidden. Remaining passes, including watermark, stay on the extracted
  // implementation so the export itself remains a thin trampoline.
  ObfuscationConfig StubCfg;
  StubCfg.budgetMultiplier = Orig.budgetMultiplier;
  StubCfg.budgetHardCap = Orig.budgetHardCap;
  if (auto ICall = Orig.getPassConfig("icall"))
    StubCfg.passes.push_back(*ICall);
  else if (Cfg.composeICall)
    ensureICall(StubCfg);
  if (StubCfg.passes.empty())
    Cache->PerFunction.erase(&Stub);
  else
    Cache->PerFunction[&Stub] = std::move(StubCfg);
}

static Function *extractBodyToImpl(Function &F, uint64_t Seed) {
  Module &M = *F.getParent();
  LLVMContext &Ctx = M.getContext();

  Function *ImplF =
      Function::Create(F.getFunctionType(), GlobalValue::InternalLinkage,
                       makeImplName(M, F, Seed), &M);
  ImplF->setCallingConv(F.getCallingConv());
  ImplF->setAttributes(F.getAttributes());
  // LLVM requires default visibility on local-linkage symbols. Internal
  // linkage already keeps the implementation out of .dynsym; after strip
  // it appears as an anonymous sub_XXXX.
  ImplF->setVisibility(GlobalValue::DefaultVisibility);
  ImplF->setDSOLocal(true);
  ImplF->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
  if (F.hasGC())
    ImplF->setGC(F.getGC());
  stripInlineAttrs(*ImplF);
  ImplF->addFnAttr(Attribute::NoInline);
  ImplF->addFnAttr(ImplAttr);

  if (F.hasPersonalityFn())
    ImplF->setPersonalityFn(F.getPersonalityFn());
  if (DISubprogram *SP = F.getSubprogram()) {
    ImplF->setSubprogram(SP);
    F.setSubprogram(nullptr);
  }

  ImplF->splice(ImplF->begin(), &F);

  for (Argument &Arg : F.args())
    Arg.replaceAllUsesWith(ImplF->getArg(Arg.getArgNo()));

  // Rebuild F as a thin forwarding stub.
  F.setPersonalityFn(nullptr);
  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", &F);
  IRBuilder<> B(Entry);
  SmallVector<Value *, 8> Args;
  Args.reserve(F.arg_size());
  for (Argument &Arg : F.args())
    Args.push_back(&Arg);

  CallInst *CI = B.CreateCall(ImplF, Args);
  CI->setCallingConv(F.getCallingConv());
  CI->setAttributes(callSiteAttrs(Ctx, F));
  CI->setDebugLoc(DebugLoc());

  if (F.getReturnType()->isVoidTy()) {
    ReturnInst *RI = B.CreateRetVoid();
    RI->setDebugLoc(DebugLoc());
  } else {
    ReturnInst *RI = B.CreateRet(CI);
    RI->setDebugLoc(DebugLoc());
  }

  F.addFnAttr(StubbedAttr);
  stripInlineAttrs(F);
  return ImplF;
}

static bool stubFunction(Function &F, ObfuscationAnnotationCache *Cache,
                         uint64_t Seed, const ExportStubConfig &Cfg) {
  if (const char *Reason = skipReason(F, Cfg)) {
    if (ObfVerbose)
      errs() << "[stub] skip " << F.getName() << ": " << Reason << "\n";
    return false;
  }

  ObfuscationConfig Orig;
  if (Cache)
    Orig = Cache->getConfig(F);

  Function *ImplF = extractBodyToImpl(F, Seed);
  propagateConfig(Cache, F, *ImplF, Orig, Cfg);
  ++ExportStubFunctions;
  if (ObfVerbose)
    errs() << "[stub] " << F.getName() << " -> " << ImplF->getName() << "\n";
  return true;
}

static bool functionWantsStub(const ObfuscationConfig &Cfg) {
  return Cfg.isPassEnabled("stub");
}

} // namespace

PreservedAnalyses ExportStubModulePass::run(Module &M,
                                            ModuleAnalysisManager &MAM) {
  auto &Cache = MAM.getResult<ObfuscationAnnotationAnalysis>(M);
  if (!Cache.hasAnyConfig())
    return PreservedAnalyses::all();

  SmallVector<Function *, 16> Work;
  for (Function &F : M) {
    if (F.isDeclaration())
      continue;
    const ObfuscationConfig &Cfg = Cache.getConfig(F);
    if (!functionWantsStub(Cfg))
      continue;
    Work.push_back(&F);
  }

  bool Changed = false;
  for (Function *F : Work) {
    auto PC = Cache.getConfig(*F).getPassConfig("stub");
    if (!PC)
      continue;
    ExportStubConfig Cfg = ExportStubConfig::fromPassConfig(*PC);
    if (!Cfg.enable)
      continue;
    Changed |= stubFunction(*F, &Cache, Cache.getFunctionSeed(*F), Cfg);
  }

  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

PreservedAnalyses ExportStubPass::run(Function &F,
                                      FunctionAnalysisManager &AM) {
  if (F.isDeclaration() || alreadyStubbed(F))
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx Ctx(F, AM, "stub");
  auto PC = Ctx.OC.getPassConfig("stub");
  if (!PC || !PC->enabled)
    return PreservedAnalyses::all();

  ExportStubConfig Cfg = ExportStubConfig::fromPassConfig(*PC);
  if (!Cfg.enable)
    return PreservedAnalyses::all();

  auto &Proxy = AM.getResult<ModuleAnalysisManagerFunctionProxy>(F);
  auto *Cache = Proxy.getCachedResult<ObfuscationAnnotationAnalysis>(
      *F.getParent());

  if (!stubFunction(F, Cache, Ctx.FnSeed, Cfg))
    return PreservedAnalyses::all();
  return PreservedAnalyses::none();
}
