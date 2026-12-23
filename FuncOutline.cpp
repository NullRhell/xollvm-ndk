#include "llvm/Transforms/Obfuscator/FuncOutline.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"
#include "llvm/Transforms/Utils/CodeExtractor.h"

#include <string>

using namespace llvm;

#define DEBUG_TYPE "outline"

STATISTIC(FuncOutlineBlocks, "Basic blocks extracted into .obf.out helpers");

namespace {

static bool isExportImpl(const Function &F) {
  return F.getName().starts_with(".obf.impl.") ||
         F.hasFnAttribute("obf-export-impl");
}

static bool isObfHelperName(const Function &F) {
  StringRef N = F.getName();
  if (isExportImpl(F))
    return false;
  return N.starts_with(".obf.") || N.starts_with("adec.") ||
         N.starts_with("__obf_") || N.starts_with("__vm_");
}

static bool isVarArgsIntrinsic(StringRef Name) {
  return Name.starts_with("llvm.va_start") || Name.starts_with("llvm.va_copy") ||
         Name.starts_with("llvm.va_end");
}

static bool functionHasCoroutineIR(const Function &F) {
  if (F.isPresplitCoroutine())
    return true;
  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      const auto *CB = dyn_cast<CallBase>(&I);
      if (!CB)
        continue;
      if (CB->getIntrinsicID() == Intrinsic::coro_begin ||
          CB->getIntrinsicID() == Intrinsic::coro_end ||
          CB->getIntrinsicID() == Intrinsic::coro_suspend ||
          CB->getIntrinsicID() == Intrinsic::coro_resume ||
          CB->getIntrinsicID() == Intrinsic::coro_destroy)
        return true;
      if (const Function *Callee = CB->getCalledFunction()) {
        StringRef Name = Callee->getName();
        if (Name.starts_with("llvm.coro.") ||
            Name.starts_with("llvm.experimental.coro."))
          return true;
      }
    }
  }
  return false;
}

static bool inlineAsmHasLabels(const CallBase &CB) {
  if (!CB.isInlineAsm())
    return false;
  if (isa<CallBrInst>(CB))
    return true;
  for (const Value *Op : CB.args())
    if (isa<BlockAddress>(Op))
      return true;
  return false;
}

static unsigned usefulInstCount(const BasicBlock &BB) {
  unsigned N = 0;
  for (const Instruction &I : BB) {
    if (isa<PHINode>(I) || I.isDebugOrPseudoInst())
      continue;
    ++N;
  }
  return N;
}

static bool blockHasUnsafeIR(const BasicBlock &BB) {
  if (BB.isEHPad() || BB.hasAddressTaken())
    return true;
  if (BlockAddress::lookup(const_cast<BasicBlock *>(&BB)))
    return true;

  for (const Instruction &I : BB) {
    if (isa<AllocaInst, VAArgInst, InvokeInst, CallBrInst, IndirectBrInst,
            ResumeInst, CatchSwitchInst, CatchPadInst, CleanupPadInst,
            CatchReturnInst, CleanupReturnInst>(I))
      return true;

    if (const auto *CB = dyn_cast<CallBase>(&I)) {
      if (CB->isMustTailCall() || CB->isInlineAsm() || inlineAsmHasLabels(*CB))
        return true;
      if (const Function *Callee = CB->getCalledFunction())
        if (isVarArgsIntrinsic(Callee->getName()))
          return true;
    }

    for (const Value *Op : I.operands()) {
      if (isa<BlockAddress>(Op))
        return true;
      // hideConstantInt / strenc slots live in the parent entry. Outlining a
      // block that still loads those slots lets CodeExtractor sink or split
      // the shares, and a later structaccess can overwrite the pair.
      if (auto *AI = dyn_cast<AllocaInst>(Op->stripPointerCasts()))
        if (llvm::obf::hasObfInstTag(*AI))
          return true;
    }
    if (llvm::obf::hasObfInstTag(I))
      return true;
  }
  return false;
}

static const char *skipFunctionReason(const Function &F) {
  if (F.isDeclaration() || F.empty())
    return "declaration";
  // Clang -O0 stamps every function with optnone. Skipping that attribute
  // would disable outlining on the repository's standard -O0 IR harness.
  if (F.hasFnAttribute(Attribute::Naked))
    return "naked";
  if (F.hasFnAttribute(Attribute::AlwaysInline))
    return "alwaysinline";
  if (functionHasCoroutineIR(F))
    return "coro";
  if (llvm::obf::isObfGenerated(F) || isObfHelperName(F))
    return "obf_helper";
  return nullptr;
}

static std::string makeOutlineName(Module &M, const Function &F, uint64_t Seed,
                                   unsigned Index) {
  uint64_t H = llvm::obf::mix64(Seed ^ llvm::obf::fnv1a64(F.getName()) ^
                                (0x9E3779B97F4A7C15ull * (Index + 1)));
  std::string Base;
  raw_string_ostream OS(Base);
  OS << ".obf.out." << format_hex_no_prefix(H, 16);
  OS.flush();
  std::string Name = Base;
  unsigned Suffix = 0;
  while (M.getNamedValue(Name))
    Name = Base + "." + std::to_string(++Suffix);
  return Name;
}

static void finalizeOutlinedHelper(Function &Outlined, StringRef Name) {
  Outlined.setName(Name);
  Outlined.setLinkage(GlobalValue::InternalLinkage);
  Outlined.setVisibility(GlobalValue::DefaultVisibility);
  Outlined.setDSOLocal(true);
  Outlined.setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
  llvm::obf::markObfNoInline(Outlined);
  llvm::obf::markObfExtracted(Outlined);
  // Extracted helpers must not keep the parent's DISubprogram: the verifier
  // rejects mismatched !dbg attachments, especially at -O0 -g.
  Outlined.setSubprogram(nullptr);
  stripDebugInfo(Outlined);
}

static bool outlineBlock(Function &F, BasicBlock &BB, uint64_t Seed,
                         unsigned Index, FunctionAnalysisManager &AM) {
  SmallVector<BasicBlock *, 1> Region{&BB};
  CodeExtractor Extractor(Region);
  if (!Extractor.isEligible())
    return false;

  CodeExtractorAnalysisCache CEAC(F);
  Function *Outlined = Extractor.extractCodeRegion(CEAC);
  if (!Outlined)
    return false;

  finalizeOutlinedHelper(*Outlined,
                         makeOutlineName(*F.getParent(), F, Seed, Index));
  llvm::obf::obfuscateExtractedHelper(F, *Outlined, AM);
  return true;
}

} // namespace

PreservedAnalyses FuncOutlinePass::run(Function &F,
                                       FunctionAnalysisManager &AM) {
  if (const char *Reason = skipFunctionReason(F)) {
    if (ObfVerbose)
      errs() << "[outline] skip " << F.getName() << ": " << Reason << "\n";
    return PreservedAnalyses::all();
  }

  llvm::obf::FuncPassCtx Ctx(F, AM, "outline");
  auto PC = Ctx.OC.getPassConfig("outline");
  if (!PC || !PC->enabled)
    return PreservedAnalyses::all();

  FuncOutlineConfig Cfg = FuncOutlineConfig::fromPassConfig(*PC);
  if (!Cfg.validate() || !Cfg.enable || Cfg.prob <= 0)
    return PreservedAnalyses::all();

  SmallVector<BasicBlock *, 32> Candidates;
  for (BasicBlock &BB : F) {
    if (&BB == &F.getEntryBlock())
      continue;
    if (usefulInstCount(BB) < Cfg.minInsts)
      continue;
    if (blockHasUnsafeIR(BB))
      continue;
    Candidates.push_back(&BB);
  }

  unsigned Outlined = 0;
  for (BasicBlock *BB : Candidates) {
    if (Outlined >= Cfg.maxOutlines)
      break;
    if (!BB || BB->getParent() != &F)
      continue;
    if (Ctx.R.range(100) >= static_cast<uint32_t>(Cfg.prob))
      continue;
    if (!outlineBlock(F, *BB, Ctx.FnSeed, Outlined, AM))
      continue;
    ++Outlined;
    ++FuncOutlineBlocks;
  }

  if (!Outlined) {
    if (ObfVerbose)
      errs() << "[outline] no eligible blocks in " << F.getName() << "\n";
    return PreservedAnalyses::all();
  }

  if (ObfVerbose)
    errs() << "[outline] " << F.getName() << ": extracted " << Outlined
           << " block(s)\n";
  return PreservedAnalyses::none();
}
