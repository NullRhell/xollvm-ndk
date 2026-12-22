#include "llvm/Transforms/Obfuscator/IndirectGlobal.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/EHUtils.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include <cctype>
#include <cstdint>
#include <string>

using namespace llvm;

#define DEBUG_TYPE "indgv"

STATISTIC(IndGvConverted, "Number of global variables made indirect");

namespace {

static std::string symSuffix(const Function &F) {
  std::string N = F.getName().str();
  if (N.empty()) {
    unsigned Idx = 0;
    for (const Function &G : *F.getParent()) {
      if (&G == &F)
        break;
      ++Idx;
    }
    N = "anon." + std::to_string(Idx);
  }
  for (char &Ch : N) {
    unsigned char U = static_cast<unsigned char>(Ch);
    if (!(std::isalnum(U) || Ch == '_' || Ch == '.'))
      Ch = '_';
  }
  return N;
}

static bool nameBlocked(StringRef Name) {
  return Name.starts_with("llvm.") || Name.starts_with(".strenc") ||
         Name.starts_with("__strenc") || Name.starts_with("strenc.") ||
         Name.starts_with("__decrypt") || Name.starts_with("__obf_") ||
         Name.starts_with(".obf.") || Name.starts_with("__vm_") ||
         Name.starts_with(".vt.") || Name.starts_with(".vtable.") ||
         Name.starts_with(".obf.wm.") || Name.starts_with("__archaic_watermark");
}

static bool isEligibleGlobal(const GlobalVariable *GV) {
  if (!GV || GV->isThreadLocal() || GV->getAddressSpace() != 0 ||
      nameBlocked(GV->getName()) || GV->hasMetadata("obf.owned.se") ||
      GV->hasMetadata("obf.watermark") ||
      GV->hasMetadata("obf.icall.cell") || GV->hasAppendingLinkage())
    return false;

  if (GV->hasSection()) {
    StringRef Sec = GV->getSection();
    if (Sec.starts_with("llvm.") || Sec == "llvm.metadata")
      return false;
  }

  Type *Ty = GV->getValueType();
  return !Ty->isTokenTy() && !Ty->isMetadataTy() && !Ty->isLabelTy();
}

// Do not recursively walk through other GlobalValues: their initializers and
// aliases are module-level uses, not instruction operands owned by this pass.
static bool containsGV(const Value *V, const GlobalVariable *GV) {
  if (V == GV)
    return true;
  if (isa<GlobalValue>(V))
    return false;
  const auto *C = dyn_cast<Constant>(V);
  if (!C)
    return false;
  for (const Use &U : C->operands())
    if (containsGV(U.get(), GV))
      return true;
  return false;
}

static bool canMaterialize(const Constant *C, const GlobalVariable *GV) {
  if (C == GV)
    return true;
  if (isa<GlobalValue>(C))
    return false;
  if (const auto *CE = dyn_cast<ConstantExpr>(C)) {
    switch (CE->getOpcode()) {
    case Instruction::GetElementPtr:
    case Instruction::PtrToInt:
    case Instruction::IntToPtr:
    case Instruction::AddrSpaceCast:
    case Instruction::BitCast:
      break;
    default:
      return !containsGV(CE, GV);
    }
    for (const Use &U : CE->operands()) {
      auto *Op = dyn_cast<Constant>(U.get());
      if (Op && containsGV(Op, GV) && !canMaterialize(Op, GV))
        return false;
    }
    return true;
  }
  if (const auto *Agg = dyn_cast<ConstantAggregate>(C)) {
    if (isa<VectorType>(Agg->getType()) &&
        cast<VectorType>(Agg->getType())->getElementCount().isScalable())
      return false;
    for (const Use &U : Agg->operands()) {
      auto *Op = dyn_cast<Constant>(U.get());
      if (Op && containsGV(Op, GV) && !canMaterialize(Op, GV))
        return false;
    }
    return true;
  }
  return !containsGV(C, GV);
}

/// Materialize supported constant-expression and aggregate trees into
/// instructions, replacing only GV with Repl. Unsupported expression kinds
/// return nullptr so their original use remains unchanged.
static Value *materialize(Constant *C, IRBuilder<> &B, GlobalVariable *GV,
                          Value *Repl) {
  if (C == GV)
    return Repl;
  if (isa<GlobalValue>(C))
    return C;

  if (auto *CE = dyn_cast<ConstantExpr>(C)) {
    SmallVector<Value *, 8> Ops;
    Ops.reserve(CE->getNumOperands());
    bool Any = false;
    for (unsigned I = 0, E = CE->getNumOperands(); I != E; ++I) {
      auto *Op = cast<Constant>(CE->getOperand(I));
      if (containsGV(Op, GV)) {
        Value *M = materialize(Op, B, GV, Repl);
        if (!M)
          return nullptr;
        Ops.push_back(M);
        Any = true;
      } else {
        Ops.push_back(Op);
      }
    }
    if (!Any)
      return CE;

    switch (CE->getOpcode()) {
    case Instruction::GetElementPtr: {
      auto *GEP = cast<GEPOperator>(CE);
      ArrayRef<Value *> Idx(Ops.begin() + 1, Ops.end());
      if (GEP->isInBounds())
        return B.CreateInBoundsGEP(GEP->getSourceElementType(), Ops[0], Idx,
                                   "indgv.gep");
      return B.CreateGEP(GEP->getSourceElementType(), Ops[0], Idx,
                         "indgv.gep");
    }
    case Instruction::PtrToInt:
      return B.CreatePtrToInt(Ops[0], CE->getType(), "indgv.p2i");
    case Instruction::IntToPtr:
      return B.CreateIntToPtr(Ops[0], CE->getType(), "indgv.i2p");
    case Instruction::AddrSpaceCast:
      return B.CreateAddrSpaceCast(Ops[0], CE->getType(), "indgv.asc");
    case Instruction::BitCast:
      return B.CreateBitCast(Ops[0], CE->getType(), "indgv.bc");
    default:
      return nullptr;
    }
  }

  if (auto *Agg = dyn_cast<ConstantAggregate>(C)) {
    Value *Result = UndefValue::get(Agg->getType());
    if (isa<VectorType>(Agg->getType()) &&
        cast<VectorType>(Agg->getType())->getElementCount().isScalable())
      return nullptr;

    for (unsigned I = 0, E = Agg->getNumOperands(); I != E; ++I) {
      auto *Element = cast<Constant>(Agg->getOperand(I));
      Value *V = containsGV(Element, GV)
                     ? materialize(Element, B, GV, Repl)
                     : static_cast<Value *>(Element);
      if (!V)
        return nullptr;
      if (isa<VectorType>(Agg->getType()))
        Result = B.CreateInsertElement(
            Result, V, ConstantInt::get(Type::getInt32Ty(B.getContext()), I),
            "indgv.vec");
      else {
        unsigned Index[] = {I};
        Result = B.CreateInsertValue(Result, V, Index, "indgv.aggregate");
      }
    }
    return Result;
  }

  return containsGV(C, GV) ? nullptr : C;
}

/// Build an independent private resolver for this function. IDs are
/// per-function randomized constants; no pointer table or shared decoder is
/// emitted. The resolver remains noinline/optnone to avoid exposing its
/// address-selection body through ordinary inlining/optimization.
static Function *buildGlobalResolver(Function &Owner,
                                     ArrayRef<GlobalVariable *> Globals,
                                     ArrayRef<uint32_t> IDs) {
  if (Globals.empty() || Globals.size() != IDs.size())
    return nullptr;

  Module &M = *Owner.getParent();
  LLVMContext &C = M.getContext();
  Type *I32 = Type::getInt32Ty(C);
  Type *PtrTy = PointerType::getUnqual(C);
  FunctionType *FT = FunctionType::get(PtrTy, {I32}, false);

  std::string Name = "__obf_indgv_resolve." + symSuffix(Owner);
  while (M.getFunction(Name))
    Name += ".x";

  Function *Resolver =
      Function::Create(FT, GlobalValue::PrivateLinkage, Name, M);
  Resolver->addFnAttr(Attribute::NoInline);
  Resolver->addFnAttr(Attribute::OptimizeNone);
  Resolver->addFnAttr(Attribute::NoUnwind);
  llvm::obf::markObfGenerated(*Resolver);

  BasicBlock *Entry = BasicBlock::Create(C, "entry", Resolver);
  BasicBlock *Invalid = BasicBlock::Create(C, "invalid", Resolver);
  Argument *Id = Resolver->getArg(0);
  Id->setName("global.id");

  IRBuilder<> B(Entry);
  SwitchInst *Dispatch =
      B.CreateSwitch(Id, Invalid, static_cast<unsigned>(Globals.size()));

  for (unsigned I = 0; I < Globals.size(); ++I) {
    BasicBlock *Case =
        BasicBlock::Create(C, "global.case", Resolver);
    IRBuilder<> CB(Case);
    CB.CreateRet(Globals[I]);
    Dispatch->addCase(ConstantInt::get(cast<IntegerType>(I32), IDs[I]), Case);
  }

  IRBuilder<> IB(Invalid);
  IB.CreateRet(ConstantPointerNull::get(cast<PointerType>(PtrTy)));
  return Resolver;
}

static Value *resolveGlobal(IRBuilder<> &B, Function *Resolver,
                            uint32_t ID, StringRef Tag) {
  Value *Id = ConstantInt::get(Type::getInt32Ty(B.getContext()), ID);
  return B.CreateCall(Resolver->getFunctionType(), Resolver, {Id},
                      (Tag + ".resolved").str());
}

static bool isInsertBarrier(const Instruction *I) {
  if (!I || I->isEHPad())
    return true;
  return isa<PHINode, LandingPadInst, CatchSwitchInst, FuncletPadInst,
             CatchReturnInst, CleanupReturnInst, ResumeInst, UnreachableInst>(I);
}

static bool isInlineAsmCall(const Instruction *I) {
  const auto *CB = dyn_cast<CallBase>(I);
  return CB && CB->isInlineAsm();
}

static bool useIsRewriteable(const Instruction *I) {
  if (isInsertBarrier(I) || isInlineAsmCall(I))
    return false;
  // A call inserted in a funclet needs a funclet operand bundle. Conservatively
  // leave all uses in EH regions direct rather than manufacture an invalid call.
  return I->getFunction() && !llvm::obf::isInEHRegion(I->getParent());
}

/// Follow a global's constant-user graph until instruction operands are found.
/// This handles nested ConstantExpr and aggregate constants while deliberately
/// stopping at aliases and other GlobalValues (module-level semantics).
static void collectInstructionUses(Value *Root, Function &F,
                                   SmallVectorImpl<Use *> &Out) {
  SmallVector<Value *, 16> Worklist;
  DenseSet<Value *> Visited;
  DenseSet<Use *> SeenUses;
  Worklist.push_back(Root);

  while (!Worklist.empty()) {
    Value *Current = Worklist.pop_back_val();
    if (!Visited.insert(Current).second)
      continue;

    for (Use &U : Current->uses()) {
      User *Usr = U.getUser();
      if (auto *I = dyn_cast<Instruction>(Usr)) {
        if (I->getFunction() == &F && SeenUses.insert(&U).second)
          Out.push_back(&U);
        continue;
      }
      if (isa<GlobalValue>(Usr))
        continue; // aliases and global initializers are not function-local.
      if (isa<Constant>(Usr))
        Worklist.push_back(cast<Value>(Usr));
    }
  }
}

} // namespace

PreservedAnalyses IndirectGlobalPass::run(Function &F,
                                          FunctionAnalysisManager &AM) {
  if (F.isDeclaration() || llvm::obf::isObfGenerated(F) ||
      F.hasFnAttribute(Attribute::Naked))
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx Ctx(F, AM, "indgv");
  auto PC = Ctx.OC.getPassConfig("indgv");
  if (!PC || !PC->enabled)
    return PreservedAnalyses::all();

  IndirectSiteConfig Cfg =
      IndirectSiteConfig::fromPassConfig(*PC, "indgv");
  if (!Cfg.validate("indgv")) {
    llvm::obf::recordObfPassSkip(
        *AM.getResult<FunctionObfContextAnalysis>(F), "indgv",
        "invalid_config");
    return PreservedAnalyses::all();
  }
  if (!Cfg.enable || Cfg.prob <= 0)
    return PreservedAnalyses::all();

  if (Cfg.moduleScope) {
    errs() << "[indgv] " << F.getName()
           << ": scope=module is unsupported; use scope=function\n";
    return PreservedAnalyses::all();
  }

  // Collect globals referenced by this function before creating our resolver.
  SmallVector<GlobalVariable *, 16> Used;
  DenseSet<GlobalVariable *> SeenGlobals;
  auto NoteGlobal = [&](GlobalVariable *GV) {
    if (isEligibleGlobal(GV) && SeenGlobals.insert(GV).second)
      Used.push_back(GV);
  };

  SmallVector<const Value *, 32> Worklist;
  DenseSet<const Value *> Visited;
  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      for (Use &Operand : I.operands()) {
        Worklist.clear();
        Visited.clear();
        Worklist.push_back(Operand.get());
        while (!Worklist.empty()) {
          const Value *Current = Worklist.pop_back_val();
          if (!Current || !Visited.insert(Current).second)
            continue;
          if (auto *GV = dyn_cast<GlobalVariable>(Current)) {
            NoteGlobal(const_cast<GlobalVariable *>(GV));
            continue;
          }
          if (isa<GlobalValue>(Current))
            continue;
          if (const auto *C = dyn_cast<Constant>(Current))
            for (const Use &U : C->operands())
              Worklist.push_back(U.get());
        }
      }
    }
  }

  if (Used.empty()) {
    if (ObfVerbose)
      errs() << "[indgv] " << F.getName() << ": no eligible globals\n";
    return PreservedAnalyses::all();
  }

  llvm::obf::Rng SelectRng = Ctx.R.fork("indgv.select");
  llvm::obf::Rng IdRng = Ctx.R.fork("indgv.ids");
  SmallVector<GlobalVariable *, 16> Chosen;
  for (GlobalVariable *GV : Used) {
    if (SelectRng.range(100) >= static_cast<uint32_t>(Cfg.prob))
      continue;
    Chosen.push_back(GV);
    if (Cfg.maxSites && Chosen.size() >= Cfg.maxSites)
      break;
  }
  if (Chosen.empty())
    return PreservedAnalyses::all();

  SmallVector<uint32_t, 16> IDs;
  DenseSet<uint32_t> UniqueIDs;
  DenseMap<GlobalVariable *, uint32_t> IDOf;
  for (GlobalVariable *GV : Chosen) {
    uint32_t ID;
    do {
      ID = static_cast<uint32_t>(IdRng.u64());
    } while (!UniqueIDs.insert(ID).second);
    IDs.push_back(ID);
    IDOf[GV] = ID;
  }

  Function *Resolver = nullptr;
  auto GetResolver = [&]() -> Function * {
    if (!Resolver)
      Resolver = buildGlobalResolver(F, Chosen, IDs);
    return Resolver;
  };

  unsigned ConvertedGlobals = 0;
  unsigned RewrittenUses = 0;

  for (GlobalVariable *GV : Chosen) {
    SmallVector<Use *, 16> Uses;
    collectInstructionUses(GV, F, Uses);
    if (Uses.empty())
      continue;

    const uint32_t ID = IDOf.lookup(GV);
    DenseMap<BasicBlock *, Value *> PredResolved;
    bool Touched = false;

    for (Use *UPtr : Uses) {
      User *Usr = UPtr->getUser();
      auto *I = dyn_cast<Instruction>(Usr);
      if (!I || I->getFunction() != &F)
        continue;

      if (auto *PN = dyn_cast<PHINode>(I)) {
        BasicBlock *Pred = PN->getIncomingBlock(
            PN->getIncomingValueNumForOperand(UPtr->getOperandNo()));
        if (!Pred || !llvm::obf::hasTerminatorCompat(*Pred) ||
            llvm::obf::isInEHRegion(Pred))
          continue;

        auto *Root = dyn_cast<Constant>(UPtr->get());
        if (UPtr->get() != GV && (!Root || !canMaterialize(Root, GV)))
          continue;

        Value *&Resolved = PredResolved[Pred];
        if (!Resolved) {
          IRBuilder<> B(Pred->getTerminator());
          Function *R = GetResolver();
          if (!R)
            continue;
          Resolved = resolveGlobal(B, R, ID, "indgv.phi");
        }

        Value *Replacement = Resolved;
        if (UPtr->get() != GV) {
          IRBuilder<> B(Pred->getTerminator());
          Replacement = materialize(Root, B, GV, Resolved);
          if (!Replacement)
            continue;
        }
        UPtr->set(Replacement);
        Touched = true;
        ++RewrittenUses;
        continue;
      }

      if (!useIsRewriteable(I))
        continue;

      auto *Root = dyn_cast<Constant>(UPtr->get());
      if (UPtr->get() != GV && (!Root || !canMaterialize(Root, GV)))
        continue;

      Function *R = GetResolver();
      if (!R)
        continue;
      IRBuilder<> B(I);
      Value *Resolved = resolveGlobal(B, R, ID, "indgv");
      Value *Replacement = Resolved;

      if (UPtr->get() != GV) {
        Replacement = materialize(Root, B, GV, Resolved);
        if (!Replacement)
          continue;
      }

      UPtr->set(Replacement);
      Touched = true;
      ++RewrittenUses;
    }

    if (Touched) {
      ++ConvertedGlobals;
      ++IndGvConverted;
    }
  }

  if (!Resolver)
    return PreservedAnalyses::all();

  if (ObfVerbose)
    errs() << "[indgv] " << F.getName() << ": indirect "
           << ConvertedGlobals << " global(s), " << RewrittenUses
           << " use(s), randomized per-function switch IDs; EH/aliases and "
              "unsupported constant users remain direct\n";

  return ConvertedGlobals ? PreservedAnalyses::none()
                           : PreservedAnalyses::all();
}
