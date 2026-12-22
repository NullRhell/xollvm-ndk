#include "llvm/Transforms/Obfuscator/IndirectBranch.h"
#include "llvm/Transforms/Obfuscator/TargetCompat.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/EHUtils.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"
#include "llvm/IR/Module.h"

#include <cctype>
#include <cstdint>
#include <string>

using namespace llvm;

#define DEBUG_TYPE "indbr"

STATISTIC(IndBrConverted, "Number of direct branches converted to indirectbr");

namespace {

static bool blockIsEH(const BasicBlock *BB) {
  return BB && (BB->isEHPad() || llvm::obf::isInEHRegion(BB));
}

static bool parseLoopPolicy(const PassConfig &PC, bool &AllowLoops) {
  AllowLoops = false; // Safe default: do not add indirect dispatch in loops.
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

// Explicitly reject EH terminators and unreachable destinations. The
// indirectbr instruction cannot legally enter EH pads or funclet regions.
static bool isEligibleBranch(Instruction *Term,
                             const DominatorTree &DT) {
  if (!obfIsBranch(Term) ||
      isa<LandingPadInst, FuncletPadInst, CatchReturnInst,
          CleanupReturnInst, UnreachableInst>(Term))
    return false;

  BasicBlock *BB = Term->getParent();
  if (!BB || blockIsEH(BB) || !DT.getNode(BB))
    return false;
  if (Term->getNumSuccessors() == 0)
    return false;

  for (unsigned I = 0, E = Term->getNumSuccessors(); I != E; ++I) {
    BasicBlock *Succ = Term->getSuccessor(I);
    if (!Succ || blockIsEH(Succ) || !DT.getNode(Succ) ||
        isa<UnreachableInst>(Succ->getTerminator()))
      return false;
  }
  return true;
}

// Split critical edges before replacing the source terminator. If a split
// partially succeeds, the caller invalidates all CFG analyses even when that
// branch is subsequently skipped.
static bool splitCriticalEdges(Instruction *Term,
                               SmallVectorImpl<Instruction *> &ExtraTerms,
                               bool &Changed) {
  for (unsigned I = 0; I < Term->getNumSuccessors(); ++I) {
    if (!isCriticalEdge(Term, I))
      continue;
    BasicBlock *Mid = SplitCriticalEdge(
        Term, I, CriticalEdgeSplittingOptions(), "indbr.crit");
    if (!Mid)
      return false;
    Changed = true; // Record the CFG mutation even if later checks fail.
    if (!llvm::obf::hasTerminatorCompat(Mid))
      return false;
    Instruction *NewTerm = Mid->getTerminator();
    if (!obfIsUnconditionalBranch(NewTerm))
      return false;
    ExtraTerms.push_back(NewTerm);
  }
  return true;
}

struct BranchSite {
  Instruction *Term = nullptr;
  Value *Cond = nullptr;
  BasicBlock *Succ0 = nullptr;
  BasicBlock *Succ1 = nullptr;
};

static bool buildSite(Instruction *Term, BranchSite &Out) {
  if (!obfIsBranch(Term))
    return false;
  Out.Term = Term;
  if (obfIsUnconditionalBranch(Term)) {
    Out.Cond = nullptr;
    Out.Succ0 = Term->getSuccessor(0);
    Out.Succ1 = nullptr;
    return Out.Succ0 != nullptr;
  }
  if (Term->getNumSuccessors() < 2)
    return false;
  Out.Cond = obfBranchCondition(Term);
  Out.Succ0 = Term->getSuccessor(0);
  Out.Succ1 = Term->getSuccessor(1);
  return Out.Cond && Out.Succ0 && Out.Succ1;
}

static uint64_t modInverseOdd64(uint64_t A) {
  uint64_t Inv = 1;
  for (int I = 0; I < 6; ++I)
    Inv *= 2 - A * Inv;
  return Inv;
}

static Value *rotl64(IRBuilder<> &B, Value *X, unsigned R) {
  R &= 63u;
  if (!R)
    return X;
  Type *I64 = X->getType();
  return B.CreateOr(B.CreateShl(X, ConstantInt::get(I64, R)),
                    B.CreateLShr(X, ConstantInt::get(I64, 64u - R)),
                    "indbr.rotl");
}

static Value *rotr64(IRBuilder<> &B, Value *X, unsigned R) {
  return rotl64(B, X, (64u - (R & 63u)) & 63u);
}

/// Store each block address in a private stack cell. Decoding varies per site
/// (xor / rotate / affine / odd-multiplier) and, at higher levels, mixes a
/// runtime mask. All encodings stay PIC/PIE-safe: blockaddress is taken in
/// the same function and never stored as an absolute text relocation.
static Value *decodeBlockAddress(IRBuilder<> &B, Function &F,
                                 BasicBlock *Dest, uint64_t Salt,
                                 unsigned Level, unsigned Kind,
                                 GlobalVariable *RuntimeMask, StringRef Tag) {
  if (!Salt)
    Salt = 0x9e3779b97f4a7c15ull;

  LLVMContext &C = F.getContext();
  Type *I64 = Type::getInt64Ty(C);
  Instruction *IP = &*F.getEntryBlock().getFirstInsertionPt();
  IRBuilder<> EntryB(IP);
  AllocaInst *Cell = EntryB.CreateAlloca(I64, nullptr,
                                         (Tag + ".cell").str());
  Cell->setAlignment(Align(8));

  Value *CellAddress = B.CreatePtrToInt(Cell, I64, (Tag + ".cell.addr").str());
  Value *Mask = B.CreateXor(CellAddress, ConstantInt::get(I64, Salt),
                            (Tag + ".mask").str());
  if (RuntimeMask) {
    LoadInst *RM = B.CreateLoad(I64, RuntimeMask, (Tag + ".rtmask").str());
    RM->setVolatile(true);
    RM->setAlignment(Align(8));
    Mask = B.CreateXor(Mask, RM, (Tag + ".mask.rt").str());
  }
  Value *Raw = B.CreatePtrToInt(BlockAddress::get(&F, Dest), I64,
                                (Tag + ".raw").str());

  unsigned Family = Kind % ((Level >= 3) ? 4u : (Level >= 2 ? 3u : 2u));
  Value *Encoded = nullptr;
  Value *Decoded = nullptr;
  if (Family == 1) {
    unsigned Rot = 1u + static_cast<unsigned>(Salt % 63u);
    Encoded = B.CreateXor(rotl64(B, Raw, Rot), Mask, (Tag + ".encoded").str());
    StoreInst *Store = B.CreateStore(Encoded, Cell);
    Store->setVolatile(true);
    Store->setAlignment(Align(8));
    LoadInst *Loaded = B.CreateLoad(I64, Cell, (Tag + ".loaded").str());
    Loaded->setVolatile(true);
    Loaded->setAlignment(Align(8));
    Decoded = rotr64(B, B.CreateXor(Loaded, Mask, (Tag + ".rx").str()), Rot);
  } else if (Family == 2) {
    uint64_t Mul = Salt | 1ull;
    uint64_t Add = Salt * 0x9e3779b97f4a7c15ull;
    uint64_t Inv = modInverseOdd64(Mul);
    Encoded = B.CreateXor(
        B.CreateAdd(B.CreateMul(Raw, ConstantInt::get(I64, Mul)),
                    ConstantInt::get(I64, Add)),
        Mask, (Tag + ".encoded").str());
    StoreInst *Store = B.CreateStore(Encoded, Cell);
    Store->setVolatile(true);
    Store->setAlignment(Align(8));
    LoadInst *Loaded = B.CreateLoad(I64, Cell, (Tag + ".loaded").str());
    Loaded->setVolatile(true);
    Loaded->setAlignment(Align(8));
    Value *T = B.CreateXor(Loaded, Mask, (Tag + ".ax").str());
    Decoded = B.CreateMul(B.CreateSub(T, ConstantInt::get(I64, Add)),
                          ConstantInt::get(I64, Inv), (Tag + ".decoded").str());
  } else if (Family == 3) {
    uint64_t Mul = (Salt ^ 0xD1B54A32D192ED03ull) | 1ull;
    uint64_t Inv = modInverseOdd64(Mul);
    Encoded = B.CreateMul(B.CreateXor(Raw, Mask), ConstantInt::get(I64, Mul),
                          (Tag + ".encoded").str());
    StoreInst *Store = B.CreateStore(Encoded, Cell);
    Store->setVolatile(true);
    Store->setAlignment(Align(8));
    LoadInst *Loaded = B.CreateLoad(I64, Cell, (Tag + ".loaded").str());
    Loaded->setVolatile(true);
    Loaded->setAlignment(Align(8));
    Decoded = B.CreateXor(B.CreateMul(Loaded, ConstantInt::get(I64, Inv)), Mask,
                          (Tag + ".decoded").str());
  } else {
    Encoded = B.CreateXor(Raw, Mask, (Tag + ".encoded").str());
    StoreInst *Store = B.CreateStore(Encoded, Cell);
    Store->setVolatile(true);
    Store->setAlignment(Align(8));
    LoadInst *Loaded = B.CreateLoad(I64, Cell, (Tag + ".loaded").str());
    Loaded->setVolatile(true);
    Loaded->setAlignment(Align(8));
    Decoded = B.CreateXor(Loaded, Mask, (Tag + ".decoded").str());
  }
  if (Level >= 3) {
    unsigned Rot = 1u + static_cast<unsigned>((Salt >> 7) % 63u);
    Decoded = rotr64(B, rotl64(B, Decoded, Rot), Rot);
  }
  return B.CreateIntToPtr(Decoded, PointerType::getUnqual(C),
                          (Tag + ".address").str());
}

} // namespace

PreservedAnalyses IndirectBranchPass::run(Function &F,
                                          FunctionAnalysisManager &AM) {
  if (F.isDeclaration() || llvm::obf::isObfGenerated(F) ||
      F.hasFnAttribute(Attribute::Naked))
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx Ctx(F, AM, "indbr");
  auto PC = Ctx.OC.getPassConfig("indbr");
  if (!PC || !PC->enabled)
    return PreservedAnalyses::all();

  IndirectSiteConfig Cfg =
      IndirectSiteConfig::fromPassConfig(*PC, "indbr");
  if (!Cfg.validate("indbr")) {
    llvm::obf::recordObfPassSkip(
        *AM.getResult<FunctionObfContextAnalysis>(F), "indbr",
        "invalid_config");
    return PreservedAnalyses::all();
  }
  if (!Cfg.enable || Cfg.prob <= 0)
    return PreservedAnalyses::all();

  if (PC->params.count("mode") || PC->params.count("cache"))
    errs() << "[indbr] warning: 'mode'/'cache' are deprecated no-ops\n";

  const unsigned Level = Cfg.level ? Cfg.level : 1u;
  GlobalVariable *RuntimeMask = nullptr;
  if (Level >= 2) {
    Module &M = *F.getParent();
    RuntimeMask = M.getGlobalVariable(".obf.indbr.rtmask", true);
    if (!RuntimeMask) {
      Type *I64 = Type::getInt64Ty(F.getContext());
      RuntimeMask = new GlobalVariable(
          M, I64, /*isConstant=*/false, GlobalValue::PrivateLinkage,
          ConstantInt::get(I64, 0), ".obf.indbr.rtmask");
      RuntimeMask->setAlignment(Align(8));
      Function *Ctor = Function::Create(
          FunctionType::get(Type::getVoidTy(F.getContext()), false),
          GlobalValue::PrivateLinkage, ".obf.indbr.rtmask.init", M);
      Ctor->addFnAttr(Attribute::NoUnwind);
      llvm::obf::markObfGenerated(*Ctor);
      BasicBlock *EB = BasicBlock::Create(F.getContext(), "entry", Ctor);
      IRBuilder<> CB(EB);
      uint64_t Imm = Ctx.R.fork("indbr.rtmask").u64() | 1ull;
      CB.CreateStore(ConstantInt::get(I64, Imm), RuntimeMask)->setVolatile(true);
      CB.CreateRetVoid();
      appendToGlobalCtors(M, Ctor, 0, nullptr);
    }
  }

  const DataLayout &DL = F.getParent()->getDataLayout();
  const llvm::obf::TargetInfo TI = llvm::obf::TargetInfo::fromModule(*F.getParent());
  if (!TI.SupportsIndirectBr) {
    if (ObfVerbose)
      errs() << "[indbr] " << F.getName() << ": target lacks indirectbr support\n";
    return PreservedAnalyses::all();
  }
  if (DL.getPointerSizeInBits(0) != 64 || DL.isNonIntegralAddressSpace(0)) {
    if (ObfVerbose)
      errs() << "[indbr] " << F.getName()
             << ": stack decoding requires integral 64-bit pointers\n";
    return PreservedAnalyses::all();
  }

  if (Cfg.moduleScope) {
    errs() << "[indbr] " << F.getName()
           << ": scope=module is unsupported; use scope=function\n";
    return PreservedAnalyses::all();
  }

  bool AllowLoops = false;
  if (!parseLoopPolicy(*PC, AllowLoops)) {
    errs() << "[indbr] " << F.getName()
           << ": loops must be skip or include\n";
    return PreservedAnalyses::all();
  }

  // These analyses are used only while collecting candidates. Any CFG change
  // below returns PreservedAnalyses::none(), invalidating DT and LoopInfo.
  DominatorTree &DT = AM.getResult<DominatorTreeAnalysis>(F);
  LoopInfo &LI = AM.getResult<LoopAnalysis>(F);
  llvm::obf::Rng SelectRng = Ctx.R.fork("select");

  SmallVector<Instruction *, 32> Candidates;
  for (BasicBlock &BB : F) {
    if (!llvm::obf::hasTerminatorCompat(BB))
      continue;
    if (!AllowLoops && LI.getLoopFor(&BB))
      continue;
    Instruction *Term = BB.getTerminator();
    if (!isEligibleBranch(Term, DT))
      continue;
    if (SelectRng.range(100) >= static_cast<uint32_t>(Cfg.prob))
      continue;
    Candidates.push_back(Term);
    if (Cfg.maxSites && Candidates.size() >= Cfg.maxSites)
      break;
  }

  if (Candidates.empty()) {
    if (ObfVerbose)
      errs() << "[indbr] " << F.getName()
             << ": no eligible non-loop branches\n";
    return PreservedAnalyses::all();
  }

  bool SplitAny = false;
  SmallVector<BranchSite, 32> Sites;
  Sites.reserve(Candidates.size());
  for (Instruction *Term : Candidates) {
    if (Cfg.maxSites && Sites.size() >= Cfg.maxSites)
      break;
    SmallVector<Instruction *, 4> SplitTerms;
    bool SplitChanged = false;
    const bool EdgesReady =
        splitCriticalEdges(Term, SplitTerms, SplitChanged);
    SplitAny |= SplitChanged;
    if (!EdgesReady)
      continue;

    BranchSite S;
    if (buildSite(Term, S))
      Sites.push_back(S);
    for (Instruction *ET : SplitTerms) {
      if (Cfg.maxSites && Sites.size() >= Cfg.maxSites)
        break;
      BranchSite ES;
      if (buildSite(ET, ES))
        Sites.push_back(ES);
    }
  }

  if (Sites.empty()) {
    if (ObfVerbose)
      errs() << "[indbr] " << F.getName()
             << ": branches skipped after critical-edge/EH checks\n";
    return SplitAny ? PreservedAnalyses::none() : PreservedAnalyses::all();
  }

  unsigned Converted = 0;
  for (const BranchSite &S : Sites) {
    IRBuilder<> B(S.Term);
    std::string SiteTag = "indbr.site." + std::to_string(Converted);

    uint64_t Salt0 = Ctx.R.fork(SiteTag + ".target0").u64();
    Value *Addr = decodeBlockAddress(B, F, S.Succ0, Salt0, Level,
                                     static_cast<unsigned>(Salt0), RuntimeMask,
                                     "indbr");

    SmallVector<BasicBlock *, 2> Dests;
    Dests.push_back(S.Succ0);
    if (S.Succ1) {
      uint64_t Salt1 = Ctx.R.fork(SiteTag + ".target1").u64();
      Value *FalseAddr =
          decodeBlockAddress(B, F, S.Succ1, Salt1, Level,
                             static_cast<unsigned>(Salt1), RuntimeMask,
                             "indbr.false");
      Addr = B.CreateSelect(S.Cond, Addr, FalseAddr, "indbr.sel");
      if (S.Succ1 != S.Succ0)
        Dests.push_back(S.Succ1);
    }

    IndirectBrInst *IBr = B.CreateIndirectBr(Addr, Dests.size());
    for (BasicBlock *Dest : Dests)
      IBr->addDestination(Dest);
    if (S.Term->getDebugLoc())
      IBr->setDebugLoc(S.Term->getDebugLoc());
    S.Term->eraseFromParent();
    ++Converted;
    ++IndBrConverted;
  }

  if (ObfVerbose)
    errs() << "[indbr] " << F.getName() << ": indirectbr " << Converted
           << " branch(es), encoding=per-site stack-cell decode, level="
           << Level << "\n";

  return PreservedAnalyses::none();
}
