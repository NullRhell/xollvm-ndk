#include "llvm/Transforms/Obfuscator/BogusFuncs.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Rng.h"
#include "llvm/Transforms/Obfuscator/Utils.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

#include <string>

using namespace llvm;

#define DEBUG_TYPE "bogusfuncs"

STATISTIC(BogusFuncsCreated, "Decoy .obf.aux functions generated");
STATISTIC(BogusFuncsAnchored, "Annotated functions anchored to decoys");

namespace {

constexpr unsigned ModuleDecoyCap = 64;
constexpr const char *GuardName = ".obf.aux.guard";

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

static bool functionHasCoroutineIR(const Function &F) {
  if (F.isPresplitCoroutine())
    return true;
  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      const auto *CB = dyn_cast<CallBase>(&I);
      if (!CB)
        continue;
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

static const char *skipFunctionReason(const Function &F) {
  if (F.isDeclaration() || F.empty())
    return "declaration";
  // Clang -O0 stamps every function with optnone. Skipping that attribute
  // would disable decoy generation on the repository's standard -O0 IR.
  if (F.hasFnAttribute(Attribute::Naked))
    return "naked";
  if (F.hasFnAttribute(Attribute::AlwaysInline))
    return "alwaysinline";
  if (functionHasCoroutineIR(F))
    return "coro";
  if (llvm::obf::isObfGenerated(F) || isObfHelperName(F))
    return "obf_helper";
  if (F.hasFnAttribute("obf-export-stub"))
    return "export_stub";
  return nullptr;
}

static unsigned countModuleDecoys(const Module &M) {
  unsigned N = 0;
  for (const Function &F : M)
    if (F.getName().starts_with(".obf.aux."))
      ++N;
  return N;
}

static std::string makeDecoyName(Module &M, uint64_t Seed, unsigned Index) {
  uint64_t H = llvm::obf::mix64(Seed ^ 0xD1B54A32D192ED03ull ^
                                (0xBF58476D1CE4E5B9ull * (Index + 1)));
  std::string Base;
  raw_string_ostream OS(Base);
  OS << ".obf.aux." << format_hex_no_prefix(H, 16);
  OS.flush();
  std::string Name = Base;
  unsigned Suffix = 0;
  while (M.getNamedValue(Name))
    Name = Base + "." + std::to_string(++Suffix);
  return Name;
}

static GlobalVariable *getOrCreateGuard(Module &M) {
  if (GlobalVariable *GV = M.getNamedGlobal(GuardName))
    return GV;
  Type *I32 = Type::getInt32Ty(M.getContext());
  auto *GV = new GlobalVariable(M, I32, /*isConstant=*/false,
                                GlobalValue::InternalLinkage,
                                ConstantInt::get(I32, 0), GuardName);
  GV->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
  GV->setDSOLocal(true);
  return GV;
}

static Function *createDecoy(Module &M, uint64_t Seed, unsigned Index,
                             ArrayRef<Function *> Earlier,
                             llvm::obf::Rng &R) {
  LLVMContext &Ctx = M.getContext();
  Type *I32 = Type::getInt32Ty(Ctx);
  Type *Ptr = PointerType::getUnqual(Ctx);
  FunctionType *FT = FunctionType::get(I32, {I32, I32, Ptr}, false);
  Function *Fn = Function::Create(FT, GlobalValue::InternalLinkage,
                                  makeDecoyName(M, Seed, Index), &M);
  Fn->setDSOLocal(true);
  Fn->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
  llvm::obf::markObfNoInline(*Fn);
  Fn->addFnAttr(Attribute::NoUnwind);
  llvm::obf::markObfGenerated(*Fn);

  Argument *A = Fn->getArg(0);
  Argument *B = Fn->getArg(1);
  Argument *P = Fn->getArg(2);
  A->setName("a");
  B->setName("b");
  P->setName("p");

  BasicBlock *Entry = BasicBlock::Create(Ctx, "entry", Fn);
  BasicBlock *Loop = BasicBlock::Create(Ctx, "mix", Fn);
  BasicBlock *Split = BasicBlock::Create(Ctx, "split", Fn);
  BasicBlock *Even = BasicBlock::Create(Ctx, "even", Fn);
  BasicBlock *Odd = BasicBlock::Create(Ctx, "odd", Fn);
  BasicBlock *Join = BasicBlock::Create(Ctx, "join", Fn);

  IRBuilder<> EB(Entry);
  Value *Acc = EB.CreateXor(A, B, "acc");
  Value *Pi = EB.CreatePtrToInt(P, Type::getInt64Ty(Ctx), "pi");
  Value *Plo = EB.CreateTrunc(Pi, I32, "plo");
  Acc = EB.CreateXor(Acc, Plo, "accp");
  EB.CreateBr(Loop);

  IRBuilder<> LB(Loop);
  PHINode *Iv = LB.CreatePHI(I32, 2, "i");
  PHINode *Cur = LB.CreatePHI(I32, 2, "cur");
  Iv->addIncoming(ConstantInt::get(I32, 0), Entry);
  Cur->addIncoming(Acc, Entry);
  Value *Sh = LB.CreateLShr(Cur, ConstantInt::get(I32, 5), "sh");
  Value *X = LB.CreateXor(Cur, Sh, "x");
  // R.range(16)|1u is always odd (1..15); 33+odd is always even, which is
  // non-invertible and statistically distinguishable from the odd
  // multipliers real hash/mix code uses -- undermining this decoy's goal of
  // looking like a genuine function. 32+odd is always odd.
  Value *MulC = ConstantInt::get(I32, 32u + (R.range(16) | 1u));
  Value *Mul = LB.CreateMul(X, MulC, "mul");
  Value *Add = LB.CreateAdd(Mul, B, "add");
  Value *Next = LB.CreateXor(Add, Iv, "next");
  Value *IvNext = LB.CreateAdd(Iv, ConstantInt::get(I32, 1), "i.next");
  Value *Lim = LB.CreateAdd(LB.CreateAnd(A, ConstantInt::get(I32, 7), "n"),
                            ConstantInt::get(I32, 3), "lim");
  Value *Cont = LB.CreateICmpULT(IvNext, Lim, "cont");
  Iv->addIncoming(IvNext, Loop);
  Cur->addIncoming(Next, Loop);
  LB.CreateCondBr(Cont, Loop, Split);

  // `Next` is defined in Loop and dominates Split: Loop is Split's only
  // predecessor, and the back-edge updates the PHIs for the next iteration.
  IRBuilder<> SB(Split);
  Value *OddBit = SB.CreateAnd(Next, ConstantInt::get(I32, 1), "bit");
  SB.CreateCondBr(SB.CreateICmpEQ(OddBit, ConstantInt::get(I32, 0)), Even, Odd);

  IRBuilder<> EvB(Even);
  Value *EvV = EvB.CreateMul(Next, ConstantInt::get(I32, 3), "e");
  EvB.CreateBr(Join);

  IRBuilder<> OdB(Odd);
  Value *OdV = OdB.CreateXor(Next, ConstantInt::get(I32, 0x5a5a5a5au), "o");
  OdB.CreateBr(Join);

  IRBuilder<> JB(Join);
  PHINode *Joined = JB.CreatePHI(I32, 2, "v");
  Joined->addIncoming(EvV, Even);
  Joined->addIncoming(OdV, Odd);

  Value *Ret = Joined;
  if (!Earlier.empty() && (Index % 2u) == 1u) {
    Function *Callee = Earlier[R.range(static_cast<uint32_t>(Earlier.size()))];
    Value *Cross = JB.CreateCall(Callee, {A, Joined, P});
    Ret = JB.CreateXor(Joined, Cross, "dag");
  }
  JB.CreateRet(Ret);
  return Fn;
}

static Value *firstIntArgOrConst(Function &F, IRBuilder<> &B, unsigned Prefer,
                                 uint32_t Fallback) {
  unsigned Seen = 0;
  for (Argument &Arg : F.args()) {
    if (!Arg.getType()->isIntegerTy())
      continue;
    if (Seen++ != Prefer)
      continue;
    if (Arg.getType()->isIntegerTy(32))
      return &Arg;
    return B.CreateIntCast(&Arg, B.getInt32Ty(), false);
  }
  return ConstantInt::get(B.getInt32Ty(), Fallback);
}

static bool anchorDecoys(Function &F, ArrayRef<Function *> Decoys,
                         GlobalVariable *Guard) {
  if (Decoys.empty())
    return false;

  LLVMContext &Ctx = F.getContext();
  BasicBlock *Entry = &F.getEntryBlock();
  // Split after static allocas so they remain in the entry block and keep
  // dominating later uses. Flattening and other CFG passes require that.
  Instruction *SplitPt = Entry->getTerminator();
  for (Instruction &I : *Entry) {
    if (isa<PHINode>(I) || isa<AllocaInst>(I) || I.isDebugOrPseudoInst())
      continue;
    SplitPt = &I;
    break;
  }
  if (!SplitPt)
    return false;

  BasicBlock *Real = Entry->splitBasicBlock(SplitPt, "obf.aux.real");
  BasicBlock *Dead = BasicBlock::Create(Ctx, "obf.aux.dead", &F, Real);

  Entry->getTerminator()->eraseFromParent();
  IRBuilder<> EB(Entry);
  LoadInst *Live = EB.CreateLoad(EB.getInt32Ty(), Guard, "obf.aux.live");
  Live->setVolatile(true);
  Live->setAlignment(Align(4));
  Value *TakeDead =
      EB.CreateICmpNE(Live, ConstantInt::get(EB.getInt32Ty(), 0), "obf.aux.pred");
  EB.CreateCondBr(TakeDead, Dead, Real);

  // Keep the decoy slot in the entry block so later CFG passes such as
  // flattening still see a dominating static alloca.
  IRBuilder<> SlotB(&*Entry->getFirstInsertionPt());
  AllocaInst *Slot =
      SlotB.CreateAlloca(SlotB.getInt32Ty(), nullptr, "obf.aux.slot");
  Slot->setAlignment(Align(4));
  // If the entry split left later allocas behind, hoist them now. Only a
  // constant-size alloca is safe to hoist unconditionally: Entry always
  // precedes every other block here (it dominates but is never dominated by
  // them), so an alloca whose array-size operand is a runtime value defined
  // in the block it's being hoisted out of (e.g. a dynamic/VLA-style alloca
  // inside a loop or conditional, or in the split-off tail of the original
  // entry block) would end up using an operand that no longer dominates it
  // -- invalid IR, or a silent miscompile (allocated once in the entry block
  // from a stale/uninitialized value instead of per-iteration/per-branch). A
  // constant array size has no such dependency, so moving its definition
  // earlier is always safe.
  for (BasicBlock &BB : F) {
    if (&BB == Entry)
      continue;
    for (Instruction &I : llvm::make_early_inc_range(BB)) {
      auto *AI = dyn_cast<AllocaInst>(&I);
      if (!AI)
        continue;
      if (!isa<ConstantInt>(AI->getArraySize()))
        continue;
      AI->moveBefore(*Entry, Entry->getFirstInsertionPt());
    }
  }

  IRBuilder<> DB(Dead);
  DB.CreateStore(ConstantInt::get(DB.getInt32Ty(), 0), Slot)->setVolatile(true);
  Value *A = firstIntArgOrConst(F, DB, 0, 0x11u);
  Value *B = firstIntArgOrConst(F, DB, 1, 0x22u);
  for (Function *Decoy : Decoys)
    DB.CreateCall(Decoy, {A, B, Slot});
  DB.CreateBr(Real);
  return true;
}

} // namespace

PreservedAnalyses BogusFuncsPass::run(Function &F,
                                      FunctionAnalysisManager &AM) {
  if (const char *Reason = skipFunctionReason(F)) {
    if (ObfVerbose)
      errs() << "[bogusfuncs] skip " << F.getName() << ": " << Reason << "\n";
    return PreservedAnalyses::all();
  }

  llvm::obf::FuncPassCtx Ctx(F, AM, "bogusfuncs");
  auto PC = Ctx.OC.getPassConfig("bogusfuncs");
  if (!PC || !PC->enabled)
    return PreservedAnalyses::all();

  BogusFuncsConfig Cfg = BogusFuncsConfig::fromPassConfig(*PC);
  if (!Cfg.validate() || !Cfg.enable || Cfg.prob <= 0)
    return PreservedAnalyses::all();
  if (Ctx.R.range(100) >= static_cast<uint32_t>(Cfg.prob))
    return PreservedAnalyses::all();

  Module &M = *F.getParent();
  unsigned Existing = countModuleDecoys(M);
  if (Existing >= ModuleDecoyCap) {
    if (ObfVerbose)
      errs() << "[bogusfuncs] module decoy cap reached\n";
    return PreservedAnalyses::all();
  }

  unsigned Want = Cfg.count;
  if (Existing + Want > ModuleDecoyCap)
    Want = ModuleDecoyCap - Existing;
  if (Want == 0)
    return PreservedAnalyses::all();

  SmallVector<Function *, 16> Decoys;
  Decoys.reserve(Want);
  for (unsigned I = 0; I < Want; ++I) {
    Function *Decoy =
        createDecoy(M, Ctx.FnSeed, Existing + I, Decoys, Ctx.R);
    Decoys.push_back(Decoy);
    ++BogusFuncsCreated;
  }

  if (!anchorDecoys(F, Decoys, getOrCreateGuard(M)))
    return PreservedAnalyses::all();

  ++BogusFuncsAnchored;
  if (ObfVerbose)
    errs() << "[bogusfuncs] " << F.getName() << ": anchored " << Decoys.size()
           << " decoy(s)\n";
  return PreservedAnalyses::none();
}
