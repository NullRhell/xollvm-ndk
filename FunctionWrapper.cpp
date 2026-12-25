#include "llvm/Transforms/Obfuscator/FunctionWrapper.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Twine.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include <cstdint>
#include <string>

using namespace llvm;

#define DEBUG_TYPE "fw"

namespace {

static bool hasUnsupportedABI(const CallBase &CB) {
  if (CB.isInlineAsm() || CB.isMustTailCall() || CB.getNumOperandBundles() != 0)
    return true;
  if (CB.getType()->isTokenTy() || CB.getFunctionType()->isVarArg())
    return true;
  if (CB.hasFnAttr(Attribute::ReturnsTwice))
    return true;
  // createForwarder() builds a plain (non-convergent) wrapper function and
  // call; thunking a convergent call site through it would silently drop the
  // convergence attribute, which can change what's a legal transformation of
  // that call on targets where convergence matters (e.g. GPU-style control
  // flow).
  if (CB.isConvergent())
    return true;

  // These attributes describe caller-owned stack areas or special error
  // storage. Forwarding them through an extra frame is not generally safe.
  for (unsigned I = 0; I < CB.arg_size(); ++I) {
    AttributeSet A = CB.getAttributes().getParamAttrs(I);
    if (A.hasAttribute(Attribute::InAlloca) ||
        A.hasAttribute(Attribute::Preallocated) ||
        A.hasAttribute(Attribute::SwiftError))
      return true;
  }
  return false;
}

static bool isEligibleSite(CallBase *CB) {
  if (!CB || isa<CallBrInst>(CB) ||
      (!isa<CallInst>(CB) && !isa<InvokeInst>(CB)))
    return false;
  if (hasUnsupportedABI(*CB))
    return false;

  Function *Callee = CB->getCalledFunction();
  if (!Callee || Callee->isIntrinsic() || Callee->isVarArg() ||
      llvm::obf::isObfGenerated(*Callee))
    return false;

  // Opaque pointers do not encode the function signature in the callee
  // operand. Do not insert a wrapper unless the call-site and definition
  // agree on both the function type and calling convention.
  if (CB->getFunctionType() != Callee->getFunctionType() ||
      CB->getCallingConv() != Callee->getCallingConv())
    return false;

  if (Callee->hasFnAttribute(Attribute::Naked) ||
      Callee->hasFnAttribute(Attribute::ReturnsTwice))
    return false;
  if (Callee->isConvergent())
    return false;

  // Special stack/register ownership attributes cannot be forwarded through
  // an additional wrapper frame, whether they appear on the call or callee.
  const AttributeList &CalleeAttrs = Callee->getAttributes();
  for (unsigned I = 0; I < CB->arg_size(); ++I) {
    AttributeSet A = CalleeAttrs.getParamAttrs(I);
    if (A.hasAttribute(Attribute::InAlloca) ||
        A.hasAttribute(Attribute::Preallocated) ||
        A.hasAttribute(Attribute::SwiftError))
      return false;
  }
  return true;
}

static AttributeList getWrapperABIAttributes(CallBase &CB) {
  SmallVector<AttributeSet, 8> ParamAttrs;
  ParamAttrs.reserve(CB.arg_size());
  for (unsigned I = 0; I < CB.arg_size(); ++I)
    ParamAttrs.push_back(CB.getAttributes().getParamAttrs(I));

  // Keep return and parameter ABI attributes (sret/byval, signext/zeroext,
  // inreg, etc.). Do not blindly copy target-specific function attributes.
  return AttributeList::get(CB.getContext(), AttributeSet(),
                            CB.getAttributes().getRetAttrs(), ParamAttrs);
}

static Function *createForwarder(Function &Owner, CallBase &Call, Value *Target,
                                 unsigned Site, unsigned Layer, bool NoReturn) {
  Module &M = *Owner.getParent();
  LLVMContext &C = M.getContext();
  FunctionType *FT = Call.getFunctionType();

  std::string Name = (Twine(".fw.") + Owner.getName() + "." +
                      Twine(Site) + "." + Twine(Layer)).str();
  while (M.getFunction(Name))
    Name += ".x";

  Function *Wrapper =
      Function::Create(FT, GlobalValue::PrivateLinkage, Name, M);
  Wrapper->setCallingConv(Call.getCallingConv());
  Wrapper->setAttributes(getWrapperABIAttributes(Call));
  llvm::obf::markObfNoInline(*Wrapper);
  Wrapper->addFnAttr(Attribute::OptimizeNone);
  Wrapper->addFnAttr("obf-fw-thunk");
  llvm::obf::markObfGenerated(*Wrapper);

  if (NoReturn)
    Wrapper->addFnAttr(Attribute::NoReturn);

  BasicBlock *Entry = BasicBlock::Create(C, "entry", Wrapper);
  IRBuilder<> B(Entry);

  SmallVector<Value *, 8> Args;
  Args.reserve(Wrapper->arg_size());
  for (Argument &Arg : Wrapper->args())
    Args.push_back(&Arg);

  // Void calls cannot carry an SSA name; LLVM 21's verifier rejects that.
  CallInst *Forward = B.CreateCall(
      FT, Target, Args, FT->getReturnType()->isVoidTy() ? "" : "fw.forward");
  Forward->setCallingConv(Call.getCallingConv());
  Forward->setAttributes(Call.getAttributes());
  if (NoReturn)
    Forward->addFnAttr(Attribute::NoReturn);
  Forward->setDebugLoc(Call.getDebugLoc());

  if (NoReturn) {
    B.CreateUnreachable();
  } else if (FT->getReturnType()->isVoidTy()) {
    B.CreateRetVoid();
  } else {
    B.CreateRet(Forward);
  }

  return Wrapper;
}

} // namespace

PreservedAnalyses FunctionWrapperPass::run(Function &F,
                                           FunctionAnalysisManager &AM) {
  if (F.isDeclaration() || F.empty() || llvm::obf::isObfGenerated(F) ||
      F.hasFnAttribute(Attribute::Naked) ||
      F.hasFnAttribute(Attribute::ReturnsTwice))
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx Ctx(F, AM, "fw");
  auto PC = Ctx.OC.getPassConfig("fw");
  if (!PC || !PC->enabled)
    return PreservedAnalyses::all();

  FunctionWrapperConfig Cfg = FunctionWrapperConfig::fromPassConfig(*PC);
  if (!Cfg.validate()) {
    llvm::obf::recordObfPassSkip(
        *AM.getResult<FunctionObfContextAnalysis>(F), "fw", "invalid_config");
    return PreservedAnalyses::all();
  }
  if (!Cfg.enable || Cfg.prob == 0)
    return PreservedAnalyses::all();

  llvm::obf::Rng SelectRng = Ctx.R.fork("select");
  SmallVector<CallBase *, 32> Sites;

  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      auto *CB = dyn_cast<CallBase>(&I);
      if (!isEligibleSite(CB))
        continue;

      Function *Callee = CB->getCalledFunction();
      if (!Cfg.includeExternal && Callee->isDeclaration())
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

  unsigned Wrapped = 0;
  for (CallBase *CB : Sites) {
    Function *Callee = CB->getCalledFunction();
    if (!Callee)
      continue;

    Value *Target = Callee;
    const unsigned Site = Wrapped;
    const bool NoReturn = CB->hasFnAttr(Attribute::NoReturn) ||
                          Callee->hasFnAttribute(Attribute::NoReturn);
    for (unsigned Layer = 0; Layer < Cfg.depth; ++Layer)
      Target = createForwarder(F, *CB, Target, Site, Layer, NoReturn);

    CB->setCalledOperand(Target);
    ++Wrapped;
  }

  if (!Wrapped)
    return PreservedAnalyses::all();

  if (ObfVerbose)
    errs() << "[fw] " << F.getName() << ": wrapped " << Wrapped
           << " call site(s), depth=" << Cfg.depth
           << ", external=" << (Cfg.includeExternal ? "include" : "skip")
           << "\n";

  return PreservedAnalyses::none();
}
