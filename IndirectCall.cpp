#include "llvm/Transforms/Obfuscator/IndirectCall.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/Twine.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/EncryptedPtrTable.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <functional>
#include <string>

using namespace llvm;

#define DEBUG_TYPE "icall"

STATISTIC(ICallConverted, "Number of direct calls converted to indirect calls");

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
  for (char &C : N) {
    unsigned char U = static_cast<unsigned char>(C);
    if (!(std::isalnum(U) || C == '_' || C == '.'))
      C = '_';
  }
  return N;
}

static bool nameBlocked(StringRef Name) {
  return Name.starts_with("llvm.") || Name.starts_with("__obf_") ||
         Name.starts_with("__strenc") || Name.starts_with("__decrypt") ||
         Name.starts_with("__vcall") || Name.starts_with("__vm_") ||
         Name.starts_with(".obf.") || Name.starts_with(".strenc");
}

static bool isEligibleCall(CallBase *CB) {
  if (!CB || isa<CallBrInst>(CB))
    return false;
  if (!isa<CallInst>(CB) && !isa<InvokeInst>(CB))
    return false;
  if (CB->isInlineAsm() || CB->isMustTailCall())
    return false;

  Function *Callee = CB->getCalledFunction();
  if (!Callee || Callee->isIntrinsic() || nameBlocked(Callee->getName()))
    return false;

  // FunctionWrapper thunks are generated helpers, but their user-owned
  // call sites may be routed through icall. Other generated helpers stay out.
  if (llvm::obf::isObfGenerated(*Callee) &&
      !Callee->hasFnAttribute("obf-fw-thunk"))
    return false;

  if (Callee->isVarArg() || CB->getFunctionType()->isVarArg() ||
      CB->getType()->isTokenTy())
    return false;
  return true;
}

/// Build a private resolver for one caller function. Each caller gets its own
/// ID space and optional atomic cache; no resolver state is shared across
/// unrelated functions. The switch contains the function references, so this
/// changes call-site shape but does not conceal imported symbols.
static Function *buildRuntimeResolver(Function &Owner,
                                      ArrayRef<Function *> Callees,
                                      StringRef Name, bool UseCache) {
  if (Callees.empty())
    return nullptr;

  Module &M = *Owner.getParent();
  LLVMContext &C = M.getContext();
  Type *I32 = Type::getInt32Ty(C);
  Type *PtrTy = PointerType::getUnqual(C);
  FunctionType *FT = FunctionType::get(PtrTy, {I32}, false);

  std::string UniqueName = Name.str();
  while (M.getFunction(UniqueName))
    UniqueName += ".x";

  Function *Resolver =
      Function::Create(FT, GlobalValue::PrivateLinkage, UniqueName, M);
  Resolver->addFnAttr(Attribute::NoInline);
  Resolver->addFnAttr(Attribute::OptimizeNone);
  Resolver->addFnAttr(Attribute::NoUnwind);
  llvm::obf::markObfGenerated(*Resolver);

  BasicBlock *Entry = BasicBlock::Create(C, "entry", Resolver);
  BasicBlock *Invalid = BasicBlock::Create(C, "invalid", Resolver);
  BasicBlock *DispatchBlock =
      BasicBlock::Create(C, "dispatch", Resolver);
  Argument *Id = Resolver->getArg(0);
  Id->setName("callee.id");

  Value *CacheSlot = nullptr;
  if (UseCache) {
    ArrayType *CacheTy = ArrayType::get(PtrTy, Callees.size());
    std::string CacheName = (Twine(UniqueName) + ".cache").str();
    auto *Cache = new GlobalVariable(
        M, CacheTy, /*isConstant=*/false, GlobalValue::PrivateLinkage,
        ConstantAggregateZero::get(CacheTy), CacheName);
    Cache->setAlignment(M.getDataLayout().getPointerABIAlignment(0));

    BasicBlock *CacheLookup =
        BasicBlock::Create(C, "cache.lookup", Resolver);
    BasicBlock *CacheHit = BasicBlock::Create(C, "cache.hit", Resolver);

    IRBuilder<> EntryBuilder(Entry);
    Value *InRange = EntryBuilder.CreateICmpULT(
        Id, ConstantInt::get(cast<IntegerType>(I32), Callees.size()),
        "callee.id.valid");
    EntryBuilder.CreateCondBr(InRange, CacheLookup, Invalid);

    IRBuilder<> LookupBuilder(CacheLookup);
    CacheSlot = LookupBuilder.CreateInBoundsGEP(
        CacheTy, Cache,
        {ConstantInt::get(I32, 0), Id}, "cache.slot");
    LoadInst *Cached =
        LookupBuilder.CreateLoad(PtrTy, CacheSlot, "cache.value");
    Cached->setAtomic(AtomicOrdering::Acquire);
    Cached->setAlignment(M.getDataLayout().getPointerABIAlignment(0));
    Value *IsCached = LookupBuilder.CreateICmpNE(
        Cached, ConstantPointerNull::get(cast<PointerType>(PtrTy)),
        "cache.hit.test");
    LookupBuilder.CreateCondBr(IsCached, CacheHit, DispatchBlock);

    IRBuilder<> HitBuilder(CacheHit);
    HitBuilder.CreateRet(Cached);
  } else {
    IRBuilder<> EntryBuilder(Entry);
    Value *InRange = EntryBuilder.CreateICmpULT(
        Id, ConstantInt::get(cast<IntegerType>(I32), Callees.size()),
        "callee.id.valid");
    EntryBuilder.CreateCondBr(InRange, DispatchBlock, Invalid);
  }

  IRBuilder<> InvalidBuilder(Invalid);
  InvalidBuilder.CreateRet(ConstantPointerNull::get(cast<PointerType>(PtrTy)));

  IRBuilder<> DispatchBuilder(DispatchBlock);
  SwitchInst *Dispatch = DispatchBuilder.CreateSwitch(
      Id, Invalid, static_cast<unsigned>(Callees.size()));

  for (unsigned I = 0; I < Callees.size(); ++I) {
    BasicBlock *Case =
        BasicBlock::Create(C, "target." + std::to_string(I), Resolver);
    IRBuilder<> CaseBuilder(Case);
    if (UseCache) {
      StoreInst *Publish = CaseBuilder.CreateStore(Callees[I], CacheSlot);
      Publish->setAtomic(AtomicOrdering::Release);
      Publish->setAlignment(M.getDataLayout().getPointerABIAlignment(0));
    }
    CaseBuilder.CreateRet(Callees[I]);
    Dispatch->addCase(ConstantInt::get(cast<IntegerType>(I32), I), Case);
  }

  return Resolver;
}

/// Polymorphic resolver: each caller gets a private chain of equality
/// branches. The case order is permuted per function, unlike resolver's
/// switch-based compact ID dispatch.
static Function *buildPolymorphicResolver(Function &Owner,
                                          ArrayRef<Function *> Callees,
                                          ArrayRef<unsigned> Order,
                                          StringRef Name,
                                          bool BalancedTree) {
  if (Callees.empty() || Order.size() != Callees.size())
    return nullptr;
  Module &M = *Owner.getParent();
  LLVMContext &C = M.getContext();
  Type *I32 = Type::getInt32Ty(C);
  Type *PtrTy = PointerType::getUnqual(C);
  FunctionType *FT = FunctionType::get(PtrTy, {I32}, false);
  std::string UniqueName = Name.str();
  while (M.getFunction(UniqueName))
    UniqueName += ".x";
  Function *Resolver =
      Function::Create(FT, GlobalValue::PrivateLinkage, UniqueName, M);
  Resolver->addFnAttr(Attribute::NoInline);
  Resolver->addFnAttr(Attribute::OptimizeNone);
  Resolver->addFnAttr(Attribute::NoUnwind);
  llvm::obf::markObfGenerated(*Resolver);

  BasicBlock *Entry = BasicBlock::Create(C, "entry", Resolver);
  BasicBlock *Invalid = BasicBlock::Create(C, "invalid", Resolver);
  Argument *Id = Resolver->getArg(0);
  Id->setName("callee.id");

  IRBuilder<> EB(Entry);
  if (BalancedTree) {
    Value *InRange = EB.CreateICmpULT(
        Id, ConstantInt::get(cast<IntegerType>(I32), Callees.size()),
        "poly.id.valid");
    BasicBlock *TreeRoot = BasicBlock::Create(C, "poly.tree.root", Resolver);
    EB.CreateCondBr(InRange, TreeRoot, Invalid);

    unsigned NodeIndex = 0;
    std::function<BasicBlock *(unsigned, unsigned)> BuildTree =
        [&](unsigned Begin, unsigned End) -> BasicBlock * {
      BasicBlock *Node = BasicBlock::Create(
          C, "poly.tree." + std::to_string(NodeIndex++), Resolver);
      if (End - Begin == 1) {
        IRBuilder<> LB(Node);
        LB.CreateRet(Callees[Begin]);
        return Node;
      }
      unsigned Mid = Begin + (End - Begin) / 2;
      BasicBlock *Left = BuildTree(Begin, Mid);
      BasicBlock *Right = BuildTree(Mid, End);
      IRBuilder<> NB(Node);
      Value *GoRight = NB.CreateICmpUGE(
          Id, ConstantInt::get(cast<IntegerType>(I32), Mid),
          "poly.tree.side");
      NB.CreateCondBr(GoRight, Right, Left);
      return Node;
    };
    // BuildTree creates the root node itself; redirect the entry guard to it.
    BasicBlock *Root = BuildTree(0, static_cast<unsigned>(Callees.size()));
    TreeRoot->eraseFromParent();
    Entry->getTerminator()->eraseFromParent();
    IRBuilder<> Rewire(Entry);
    Rewire.CreateCondBr(InRange, Root, Invalid);
  } else {
    SmallVector<BasicBlock *, 32> Tests;
    SmallVector<BasicBlock *, 32> Hits;
    for (unsigned Pos = 0; Pos < Order.size(); ++Pos) {
      Tests.push_back(BasicBlock::Create(
          C, "poly.test." + std::to_string(Pos), Resolver));
      Hits.push_back(BasicBlock::Create(
          C, "poly.hit." + std::to_string(Pos), Resolver));
    }
    EB.CreateBr(Tests.front());
    for (unsigned Pos = 0; Pos < Order.size(); ++Pos) {
      BasicBlock *Next = Pos + 1 < Order.size() ? Tests[Pos + 1] : Invalid;
      IRBuilder<> TB(Tests[Pos]);
      Value *Match = TB.CreateICmpEQ(
          Id, ConstantInt::get(cast<IntegerType>(I32), Order[Pos]),
          "poly.id.match");
      TB.CreateCondBr(Match, Hits[Pos], Next);
      IRBuilder<> HB(Hits[Pos]);
      HB.CreateRet(Callees[Order[Pos]]);
    }
  }

  IRBuilder<> IB(Invalid);
  IB.CreateRet(ConstantPointerNull::get(cast<PointerType>(PtrTy)));
  return Resolver;
}

static bool parseExternalPolicy(const PassConfig &PC, bool &IncludeExternal) {
  // Keep imports visible and preserve Android linker behavior by default.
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

static bool parseCachePolicy(const PassConfig &PC, bool &UseCache) {
  UseCache = true;
  auto It = PC.params.find("cache");
  if (It == PC.params.end())
    return true;

  std::string Mode = It->second;
  for (char &Ch : Mode)
    Ch = static_cast<char>(std::tolower(static_cast<unsigned char>(Ch)));

  if (Mode == "1" || Mode == "true" || Mode == "on")
    UseCache = true;
  else if (Mode == "0" || Mode == "false" || Mode == "off")
    UseCache = false;
  else
    return false;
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

  std::string Mode = "resolver";
  if (PC->params.count("mode"))
    Mode = PC->params.at("mode");
  for (char &Ch : Mode)
    Ch = static_cast<char>(std::tolower(static_cast<unsigned char>(Ch)));
  if (Mode == "dual-share" || Mode == "dualshare")
    Mode = "dual";
  if (Mode != "resolver" && Mode != "table" && Mode != "dual" &&
      Mode != "polymorphic" && Mode != "percallsite") {
    errs() << "[icall] " << F.getName() << ": invalid mode '" << Mode
           << "' (expected resolver, table, dual, polymorphic, or percallsite)\n";
    return PreservedAnalyses::all();
  }
  if ((Mode == "resolver" || Mode == "dual" || Mode == "polymorphic" ||
       Mode == "percallsite") && Cfg.moduleScope) {
    errs() << "[icall] " << F.getName()
           << ": mode=" << Mode
           << " requires scope=function; use mode=table for module scope\n";
    return PreservedAnalyses::all();
  }

  bool IncludeExternal = false;
  if (!parseExternalPolicy(*PC, IncludeExternal)) {
    errs() << "[icall] " << F.getName()
           << ": external must be include or skip\n";
    return PreservedAnalyses::all();
  }

  bool UseCache = true;
  if (!parseCachePolicy(*PC, UseCache)) {
    errs() << "[icall] " << F.getName()
           << ": cache must be 0/1, false/true, or off/on\n";
    return PreservedAnalyses::all();
  }

  llvm::obf::Rng SelectRng = Ctx.R.fork("select");
  SmallVector<CallBase *, 32> Sites;

  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      auto *CB = dyn_cast<CallBase>(&I);
      if (!isEligibleCall(CB))
        continue;

      Function *Callee = CB->getCalledFunction();
      if (!IncludeExternal && Callee->isDeclaration())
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
      errs() << "[icall] " << F.getName() << ": no eligible calls\n";
    return PreservedAnalyses::all();
  }

  unsigned Converted = 0;
  unsigned CalleeCount = 0;

  if (Mode == "resolver" || Mode == "polymorphic") {
    SmallVector<Function *, 32> Callees;
    DenseMap<Function *, unsigned> IdOf;

    for (CallBase *CB : Sites) {
      Function *Callee = CB->getCalledFunction();
      if (!Callee || IdOf.count(Callee))
        continue;
      unsigned Id = static_cast<unsigned>(Callees.size());
      Callees.push_back(Callee);
      IdOf[Callee] = Id;
    }

    CalleeCount = static_cast<unsigned>(Callees.size());
    std::string ResolverName = "__obf_icall_resolver_" + symSuffix(F);
    Function *Resolver = nullptr;
    if (Mode == "resolver") {
      Resolver = buildRuntimeResolver(F, Callees, ResolverName, UseCache);
    } else {
      SmallVector<unsigned, 32> Order;
      for (unsigned I = 0; I < Callees.size(); ++I)
        Order.push_back(I);
      llvm::obf::Rng PolyRng = Ctx.R.fork("icall.polymorphic.order");
      for (unsigned I = static_cast<unsigned>(Order.size()); I > 1; --I) {
        unsigned J = PolyRng.range(I);
        std::swap(Order[I - 1], Order[J]);
      }
      bool BalancedTree = PolyRng.range(2) != 0;
      Resolver = buildPolymorphicResolver(
          F, Callees, Order, "__obf_icall_poly_" + symSuffix(F),
          BalancedTree);
    }
    if (!Resolver)
      return PreservedAnalyses::all();

    for (CallBase *CB : Sites) {
      Function *Callee = CB->getCalledFunction();
      if (!Callee)
        continue;
      IRBuilder<> B(CB);
      Value *Id = ConstantInt::get(
          Type::getInt32Ty(F.getContext()), IdOf.lookup(Callee));
      Value *Ptr = B.CreateCall(Resolver->getFunctionType(), Resolver,
                                {Id}, "icall.resolved");
      CB->setCalledOperand(Ptr);
      ++Converted;
      ++ICallConverted;
    }
  } else if (Mode == "percallsite") {
    unsigned SiteIndex = 0;
    for (CallBase *CB : Sites) {
      Function *Callee = CB->getCalledFunction();
      if (!Callee)
        continue;
      SmallVector<Constant *, 1> OneTarget;
      OneTarget.push_back(Callee);
      std::string SiteName = "icall.percallsite." + symSuffix(F) + "." +
                             std::to_string(SiteIndex++);
      uint64_t SiteKey = Ctx.R.fork("icall.percallsite." +
                                    std::to_string(SiteIndex)).u64();
      llvm::obf::EncryptedPtrTable SiteTable =
          llvm::obf::EncryptedPtrTable::buildFunctionTable(
              *F.getParent(), SiteName, SiteKey, OneTarget);
      if (SiteTable.empty())
        continue;
      SiteTable.arm(F);
      IRBuilder<> B(CB);
      Value *Ptr = SiteTable.decrypt(B, 0, "icall.percallsite");
      CB->setCalledOperand(Ptr);
      ++Converted;
      ++ICallConverted;
    }
    CalleeCount = Converted;
  } else {
    DenseMap<Function *, unsigned> SlotOf;
    SmallVector<Constant *, 32> Ptrs;
    auto SlotFor = [&](Function *Callee) -> unsigned {
      auto It = SlotOf.find(Callee);
      if (It != SlotOf.end())
        return It->second;
      unsigned Idx = static_cast<unsigned>(Ptrs.size());
      Ptrs.push_back(Callee);
      SlotOf[Callee] = Idx;
      return Idx;
    };
    for (CallBase *CB : Sites)
      SlotFor(CB->getCalledFunction());
    CalleeCount = static_cast<unsigned>(Ptrs.size());

    const bool DualShare = Mode == "dual";
    std::string Name = DualShare
                           ? "icall.dual." + symSuffix(F)
                           : "icall." + symSuffix(F);
    uint64_t Key = Ctx.R.fork("key").u64();
    llvm::obf::EncryptedPtrTable Table;
    if (DualShare) {
      // Keep the first dual-share implementation function-local.
      Table = llvm::obf::EncryptedPtrTable::buildFunctionTable(
          *F.getParent(), Name, Key, Ptrs, /*DualShare=*/true);
    } else if (Cfg.moduleScope) {
      uint64_t ModKey = llvm::obf::mix64(
          Ctx.MasterSeed ^ llvm::obf::fnv1a64("icall.module"));
      Table = llvm::obf::EncryptedPtrTable::buildModuleTable(
          *F.getParent(), "icall", ModKey, Ptrs);
      if (Table.empty()) {
        if (ObfVerbose)
          errs() << "[icall] " << F.getName()
                 << ": module table full, using a per-function table\n";
        Table = llvm::obf::EncryptedPtrTable::buildFunctionTable(
            *F.getParent(), Name, Key, Ptrs);
      }
    } else {
      Table = llvm::obf::EncryptedPtrTable::buildFunctionTable(
          *F.getParent(), Name, Key, Ptrs);
    }
    if (Table.empty())
      return PreservedAnalyses::all();
    Table.arm(F);
    for (CallBase *CB : Sites) {
      Function *Callee = CB->getCalledFunction();
      if (!Callee)
        continue;
      IRBuilder<> B(CB);
      Value *Ptr = Table.decrypt(B, SlotOf.lookup(Callee), "icall");
      CB->setCalledOperand(Ptr);
      ++Converted;
      ++ICallConverted;
    }
  }

  if (ObfVerbose)
    errs() << "[icall] " << F.getName() << ": indirect " << Converted
           << " call(s), " << CalleeCount << " callee(s), mode=" << Mode
           << ", cache=" << (Mode == "resolver" && UseCache ? "on" : "off")
           << ", external=" << (IncludeExternal ? "include" : "skip") << "\\n";

  return Converted ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
