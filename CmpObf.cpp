#include "llvm/Transforms/Obfuscator/CmpObf.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/MBAUtils.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

using namespace llvm;

#define DEBUG_TYPE "cmpobf"

STATISTIC(CmpObfRewritten, "Integer comparisons rewritten by cmpobf");

namespace {

static bool skipFunction(const Function &F) {
  if (F.isDeclaration() || F.empty())
    return true;
  // Clang -O0 stamps every function with optnone. Do not skip that attribute.
  if (F.hasFnAttribute(Attribute::Naked))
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

static bool eligibleInt(Type *Ty) {
  auto *IT = dyn_cast<IntegerType>(Ty);
  if (!IT)
    return false;
  unsigned BW = IT->getBitWidth();
  return BW == 8 || BW == 16 || BW == 32 || BW == 64;
}

static bool skipICmp(const ICmpInst &Cmp) {
  if (!eligibleInt(Cmp.getOperand(0)->getType()))
    return true;
  if (Cmp.getOperand(0)->getType() != Cmp.getOperand(1)->getType())
    return true;
  if (Cmp.getParent() && Cmp.getParent()->isEHPad())
    return true;
  for (const User *U : Cmp.users()) {
    if (isa<SwitchInst>(U))
      return true;
  }
  return false;
}

static Value *mbaXor(IRBuilder<> &B, llvm::obf::MbaUtils &MBA, Value *A,
                     Value *C, unsigned Level) {
  Value *X = MBA.bitwiseXor(B, A, C);
  if (Level >= 2)
    X = MBA.bitwiseXorAlt(B, A, C);
  if (Level >= 3)
    X = MBA.bitwiseXorAlt2(B, X, ConstantInt::get(X->getType(), 0));
  return X;
}

static Value *mbaSub(IRBuilder<> &B, llvm::obf::MbaUtils &MBA, Value *A,
                     Value *C, unsigned Level) {
  Value *X = MBA.sub(B, A, C);
  if (Level >= 2)
    X = MBA.subAlt(B, A, C);
  if (Level >= 3)
    X = MBA.subAlt2(B, X, ConstantInt::get(X->getType(), 0));
  return X;
}

static Value *rewriteCmp(IRBuilder<> &B, llvm::obf::MbaUtils &MBA, ICmpInst &Cmp,
                         unsigned Level, llvm::obf::Rng &R) {
  Value *LHS = Cmp.getOperand(0);
  Value *RHS = Cmp.getOperand(1);
  ICmpInst::Predicate Pred = Cmp.getPredicate();
  Type *Ty = LHS->getType();
  unsigned BW = Ty->getIntegerBitWidth();

  if (Pred == ICmpInst::ICMP_EQ || Pred == ICmpInst::ICMP_NE) {
    Value *Delta = mbaXor(B, MBA, LHS, RHS, Level);
    if (Level >= 2) {
      uint64_t Mask = R.u32();
      if (BW > 32)
        Mask |= (uint64_t)R.u32() << 32;
      if (BW < 64)
        Mask &= ((1ULL << BW) - 1ULL);
      if (Mask == 0)
        Mask = 0xA5;
      Value *M = ConstantInt::get(Ty, Mask);
      Value *L2 = mbaXor(B, MBA, LHS, M, 1);
      Value *R2 = mbaXor(B, MBA, RHS, M, 1);
      Delta = mbaXor(B, MBA, L2, R2, Level);
    }
    return B.CreateICmp(Pred, Delta, ConstantInt::get(Ty, 0), "cmpobf.eq");
  }

  bool Signed = ICmpInst::isSigned(Pred);
  Type *Wide = IntegerType::get(B.getContext(), BW * 2);
  Value *LWide = Signed ? B.CreateSExt(LHS, Wide, "cmpobf.l")
                        : B.CreateZExt(LHS, Wide, "cmpobf.l");
  Value *RWide = Signed ? B.CreateSExt(RHS, Wide, "cmpobf.r")
                        : B.CreateZExt(RHS, Wide, "cmpobf.r");
  Value *Diff = mbaSub(B, MBA, LWide, RWide, Level);
  Constant *Zero = ConstantInt::get(Wide, 0);

  switch (Pred) {
  case ICmpInst::ICMP_SLT:
  case ICmpInst::ICMP_ULT:
    return B.CreateICmpSLT(Diff, Zero, "cmpobf.lt");
  case ICmpInst::ICMP_SGT:
  case ICmpInst::ICMP_UGT:
    return B.CreateICmpSGT(Diff, Zero, "cmpobf.gt");
  case ICmpInst::ICMP_SLE:
  case ICmpInst::ICMP_ULE:
    return B.CreateICmpSLE(Diff, Zero, "cmpobf.le");
  case ICmpInst::ICMP_SGE:
  case ICmpInst::ICMP_UGE:
    return B.CreateICmpSGE(Diff, Zero, "cmpobf.ge");
  default:
    return nullptr;
  }
}

} // namespace

PreservedAnalyses CmpObfPass::run(Function &F, FunctionAnalysisManager &AM) {
  if (skipFunction(F))
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx PassCtx(F, AM, "cmpobf");
  auto PC = PassCtx.OC.getPassConfig("cmpobf");
  if (!PC)
    return PreservedAnalyses::all();

  CmpObfConfig Cfg = CmpObfConfig::fromPassConfig(*PC);
  if (!Cfg.validate() || !Cfg.enable)
    return PreservedAnalyses::all();

  auto &FOC = *AM.getResult<FunctionObfContextAnalysis>(F);
  if (FOC.HasEHPad || FOC.HasCallBr || FOC.HasMustTail) {
    llvm::obf::recordObfPassSkip(FOC, "cmpobf", "unsupported_function_shape");
    return PreservedAnalyses::all();
  }

  llvm::obf::Rng SelectRng = PassCtx.R.fork("select");
  llvm::obf::Rng MbaRng = PassCtx.R.fork("mba");
  llvm::obf::MbaUtils::Options Opts;
  Opts.EnableNonLinear = Cfg.level >= 3;
  Opts.EnableLayered = false;
  Opts.LinearTermsMin = 2;
  Opts.LinearTermsMax = 4;
  llvm::obf::MbaUtils MBA(*F.getParent(), MbaRng, "obf.cmpobf.mba.noise.i32",
                          Opts);

  SmallVector<ICmpInst *, 16> Work;
  for (BasicBlock &BB : F)
    for (Instruction &I : BB)
      if (auto *Cmp = dyn_cast<ICmpInst>(&I))
        if (!skipICmp(*Cmp))
          Work.push_back(Cmp);

  unsigned Rewritten = 0;
  for (ICmpInst *Cmp : Work) {
    if (!Cmp->getParent())
      continue;
    if (SelectRng.range(100) >= (unsigned)Cfg.prob)
      continue;
    IRBuilder<> B(Cmp);
    Value *Neu = rewriteCmp(B, MBA, *Cmp, Cfg.level, SelectRng);
    if (!Neu)
      continue;
    Neu->takeName(Cmp);
    Cmp->replaceAllUsesWith(Neu);
    Cmp->eraseFromParent();
    ++Rewritten;
    ++CmpObfRewritten;
  }

  if (Rewritten == 0) {
    llvm::obf::recordObfPassSkip(FOC, "cmpobf", "no_eligible_icmps");
    return PreservedAnalyses::all();
  }
  return PreservedAnalyses::none();
}
