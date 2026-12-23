#include "llvm/Transforms/Obfuscator/IndirectBranch.h"
#include "llvm/Transforms/Obfuscator/TargetCompat.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/EHUtils.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/MBAUtils.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>

using namespace llvm;

#define DEBUG_TYPE "indbr"

STATISTIC(IndBrConverted, "Number of direct branches converted to indirectbr");

namespace {

constexpr unsigned kMinTableSlots = 8;
constexpr unsigned kMaxDecoys = 12;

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

static bool parseBoolish(StringRef In, bool &Out) {
  std::string Mode = In.str();
  for (char &Ch : Mode)
    Ch = static_cast<char>(std::tolower(static_cast<unsigned char>(Ch)));
  if (Mode == "1" || Mode == "true" || Mode == "yes" || Mode == "on") {
    Out = true;
    return true;
  }
  if (Mode == "0" || Mode == "false" || Mode == "no" || Mode == "off") {
    Out = false;
    return true;
  }
  return false;
}

static bool parseStatefulPolicy(const PassConfig &PC, unsigned Level,
                                bool &Stateful) {
  // Default: chained state is on at level=3; level>=2 can opt in.
  Stateful = Level >= 3;
  auto It = PC.params.find("stateful");
  if (It == PC.params.end())
    return true;
  return parseBoolish(It->second, Stateful);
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

static Value *volatileLoadI64(IRBuilder<> &B, Value *Ptr, const Twine &Name) {
  LoadInst *L = B.CreateLoad(B.getInt64Ty(), Ptr, Name);
  L->setVolatile(true);
  L->setAlignment(Align(8));
  return L;
}

static void volatileStoreI64(IRBuilder<> &B, Value *Val, Value *Ptr) {
  StoreInst *S = B.CreateStore(Val, Ptr);
  S->setVolatile(true);
  S->setAlignment(Align(8));
}

static void markIndBrGlobal(GlobalVariable *G) {
  G->setAlignment(Align(8));
  G->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
  G->setDSOLocal(true);
  G->setMetadata("obf.indbr.cell", MDNode::get(G->getContext(), {}));
}

/// Intra-function label differences are compile-/assemble-time constants on
/// ELF: both @F and blockaddress(@F, %BB) live in the same function section
/// under -ffunction-sections, so the table never needs a text relocation.
static bool supportsRelativeBlockTable(const llvm::obf::TargetInfo &TI) {
  return TI.IsELF && TI.SupportsBlockAddress && TI.SupportsIndirectBr &&
         TI.PointerSizeBits == 64;
}

static Constant *relativeBlockOffset(Function &F, BasicBlock *Dest,
                                     IntegerType *I64) {
  Constant *DestInt =
      ConstantExpr::getPtrToInt(BlockAddress::get(&F, Dest), I64);
  Constant *AnchorInt = ConstantExpr::getPtrToInt(&F, I64);
  return ConstantExpr::getSub(DestInt, AnchorInt);
}

struct SlotInfo {
  BasicBlock *Dest = nullptr;
  unsigned Slot = 0;
  uint64_t Salt = 0;
  uint64_t Key = 0;
  unsigned Rot = 1;
  uint64_t Sout = 0;
};

struct RelTable {
  std::string Id;
  unsigned Level = 1;
  bool RuntimeMask = false;
  bool Stateful = false;
  GlobalVariable *Table = nullptr;
  GlobalVariable *MaskGV = nullptr;
  ArrayType *TableTy = nullptr;
  SmallVector<SlotInfo, 32> Slots;
  DenseMap<BasicBlock *, unsigned> SlotOf;
  // Stateful mode uses per-site slots so each source can key the encoding
  // with its own expected outgoing state.
  DenseMap<const Instruction *, unsigned> SiteSlot0;
  DenseMap<const Instruction *, unsigned> SiteSlot1;
  DenseMap<const Instruction *, uint64_t> SiteSout;
  llvm::obf::ChainMixKeys Mix;
};

static Value *mbaAdd(IRBuilder<> &B, Value *A, Value *C, const Twine &Name) {
  Value *X = B.CreateXor(A, C);
  Value *Y = B.CreateShl(B.CreateAnd(A, C), ConstantInt::get(B.getInt64Ty(), 1));
  return B.CreateAdd(X, Y, Name);
}

static Value *splitConst(IRBuilder<> &B, uint64_t K, llvm::obf::Rng &R,
                         const Twine &Name) {
  IntegerType *I64 = B.getInt64Ty();
  uint64_t A = R.u64();
  if (R.range(2) == 0)
    return mbaAdd(B, ConstantInt::get(I64, A), ConstantInt::get(I64, K - A),
                  Name);
  return B.CreateXor(ConstantInt::get(I64, A), ConstantInt::get(I64, K ^ A),
                     Name);
}

static AllocaInst *getOpaqueSlot(Function &F, llvm::obf::Rng &R) {
  if (AllocaInst *Existing =
          llvm::obf::findTaggedAlloca(F, "indbr.opaque.slot"))
    return Existing;
  IRBuilder<> Entry(&*F.getEntryBlock().getFirstInsertionPt());
  AllocaInst *Slot =
      Entry.CreateAlloca(Entry.getInt64Ty(), nullptr, "indbr.opaque.slot");
  llvm::obf::tagObfInst(*Slot, "indbr.opaque.slot");
  Slot->setAlignment(Align(8));
  Entry.CreateStore(ConstantInt::get(Entry.getInt64Ty(), R.u64() | 1ull), Slot)
      ->setVolatile(true);
  return Slot;
}

static Value *opaqueZero64(IRBuilder<> &B, Function &F, llvm::obf::Rng &R) {
  IntegerType *I64 = B.getInt64Ty();
  return llvm::obf::opaqueZeroDiverse64(B, R, "indbr.op");
}

static Value *obfuscateIndex(IRBuilder<> &B, Function &F, unsigned Slot,
                             unsigned Level, llvm::obf::Rng &R) {
  IntegerType *I64 = B.getInt64Ty();
  Value *Zero = opaqueZero64(B, F, R);
  unsigned Kind = R.range(Level >= 2 ? 3u : 2u);
  Value *Idx = nullptr;
  if (Kind == 0) {
    uint64_t A = (R.u64() & 0xffffull) + 1;
    Idx = B.CreateSub(splitConst(B, static_cast<uint64_t>(Slot) + A, R,
                                 "indbr.idx.c"),
                      splitConst(B, A, R, "indbr.idx.a"), "indbr.idx");
  } else if (Kind == 1) {
    uint64_t Mask = R.u64();
    Idx = B.CreateXor(splitConst(B, static_cast<uint64_t>(Slot) ^ Mask, R,
                                 "indbr.idx.e"),
                      splitConst(B, Mask, R, "indbr.idx.k"), "indbr.idx");
  } else {
    uint64_t Odd = (R.u64() | 1ull) & 0xffffull;
    if (!Odd)
      Odd = 1;
    Idx = B.CreateMul(splitConst(B, static_cast<uint64_t>(Slot) * Odd, R,
                                 "indbr.idx.e"),
                      ConstantInt::get(I64, modInverseOdd64(Odd)), "indbr.idx");
  }
  return B.CreateAdd(Idx, Zero, "indbr.idx.z");
}

static RelTable buildRelativeTable(Function &F, ArrayRef<BranchSite> Sites,
                                   unsigned Level, llvm::obf::Rng &Rng,
                                   bool Stateful,
                                   const DenseMap<const Instruction *, uint64_t> *SiteSout,
                                   const llvm::obf::ChainMixKeys *MixKeys) {
  RelTable RT;
  RT.Level = Level;
  RT.RuntimeMask = Level >= 2;
  RT.Stateful = Stateful;
  if (MixKeys)
    RT.Mix = *MixKeys;
  Module &M = *F.getParent();
  LLVMContext &C = F.getContext();
  IntegerType *I64 = Type::getInt64Ty(C);

  RT.Id = utohexstr(Rng.fork("indbr.table.id").u64());

  SmallVector<BasicBlock *, 32> Dests;
  DenseMap<BasicBlock *, unsigned> Seen;
  if (!Stateful) {
    for (const BranchSite &S : Sites) {
      if (S.Succ0 && Seen.insert({S.Succ0, Dests.size()}).second)
        Dests.push_back(S.Succ0);
      if (S.Succ1 && Seen.insert({S.Succ1, Dests.size()}).second)
        Dests.push_back(S.Succ1);
    }
  } else {
    // One real slot per outgoing site edge so the state key is unique.
    for (const BranchSite &S : Sites) {
      if (S.Succ0)
        Dests.push_back(S.Succ0);
      if (S.Succ1)
        Dests.push_back(S.Succ1);
    }
  }

  llvm::obf::Rng Layout = Rng.fork("indbr.layout");
  unsigned WantDecoys = 3 + Layout.range(4);
  if (Level >= 2)
    WantDecoys += 1;
  if (Level >= 3)
    WantDecoys += 2;
  WantDecoys = std::min(WantDecoys, kMaxDecoys);

  unsigned Total = static_cast<unsigned>(Dests.size()) + WantDecoys;
  if (Total < kMinTableSlots)
    Total = kMinTableSlots;
  WantDecoys = Total - static_cast<unsigned>(Dests.size());

  SmallVector<int, 32> Order;
  Order.reserve(Total);
  for (unsigned I = 0, E = Dests.size(); I != E; ++I)
    Order.push_back(static_cast<int>(I));
  for (unsigned I = 0; I < WantDecoys; ++I)
    Order.push_back(-1);
  Layout.shuffle(MutableArrayRef<int>(Order.data(), Order.size()));

  RT.Slots.resize(Total);
  SmallVector<Constant *, 32> TabInit;
  TabInit.reserve(Total);
  for (unsigned I = 0; I < Total; ++I) {
    SlotInfo S;
    S.Slot = I;
    S.Salt = Layout.u64() | 1ull;
    S.Key = Layout.u64();
    S.Rot = 1u + static_cast<unsigned>(Layout.range(63));
    int Src = Order[I];
    if (Src >= 0) {
      S.Dest = Dests[static_cast<unsigned>(Src)];
      if (!Stateful)
        RT.SlotOf[S.Dest] = I;
      // Placeholder; filled after the BlockAddress constants are known.
      TabInit.push_back(ConstantInt::get(I64, 0));
    } else {
      // Decoys are large random integers, never other functions' addresses,
      // so the table stays free of cross-section relocations.
      TabInit.push_back(ConstantInt::get(I64, Layout.u64()));
    }
    RT.Slots[I] = S;
  }

  RT.TableTy = ArrayType::get(I64, Total);
  RT.Table = new GlobalVariable(M, RT.TableTy, /*isConstant=*/false,
                                GlobalValue::PrivateLinkage,
                                Constant::getNullValue(RT.TableTy),
                                ".obf.indbr.t." + RT.Id);
  markIndBrGlobal(RT.Table);

  for (unsigned I = 0; I < Total; ++I) {
    SlotInfo &S = RT.Slots[I];
    if (!S.Dest)
      continue;
    // ELF can fold (BB - F) + salt in a static initializer. XOR/rotate of
    // that relocatable difference is not expressible, so those steps run
    // in the constructor after the assembler has written a plain integer.
    Constant *Rel = relativeBlockOffset(F, S.Dest, I64);
    TabInit[I] = ConstantExpr::getAdd(Rel, ConstantInt::get(I64, S.Salt));
  }
  RT.Table->setInitializer(ConstantArray::get(RT.TableTy, TabInit));

  if (Stateful) {
    DenseMap<unsigned, unsigned> SlotOfEdge;
    for (unsigned I = 0; I < Total; ++I) {
      int Src = Order[I];
      if (Src >= 0)
        SlotOfEdge[static_cast<unsigned>(Src)] = I;
    }
    unsigned Edge = 0;
    for (const BranchSite &S : Sites) {
      uint64_t Sout = 0;
      if (SiteSout) {
        auto It = SiteSout->find(S.Term);
        if (It != SiteSout->end())
          Sout = It->second;
      }
      RT.SiteSout[S.Term] = Sout;
      if (S.Succ0) {
        unsigned Slot = SlotOfEdge.lookup(Edge++);
        RT.SiteSlot0[S.Term] = Slot;
        RT.Slots[Slot].Sout = Sout;
      }
      if (S.Succ1) {
        unsigned Slot = SlotOfEdge.lookup(Edge++);
        RT.SiteSlot1[S.Term] = Slot;
        RT.Slots[Slot].Sout = Sout;
      }
    }
  }

  if (RT.RuntimeMask) {
    RT.MaskGV = new GlobalVariable(
        M, I64, /*isConstant=*/false, GlobalValue::PrivateLinkage,
        ConstantInt::get(I64, 0), ".obf.indbr.m." + RT.Id);
    markIndBrGlobal(RT.MaskGV);
  }

  FunctionType *CtorTy = FunctionType::get(Type::getVoidTy(C), false);
  Function *Ctor = Function::Create(CtorTy, GlobalValue::PrivateLinkage,
                                    ".obf.indbr.ctor." + RT.Id, M);
  Ctor->addFnAttr(Attribute::NoUnwind);
  Ctor->setDSOLocal(true);
  llvm::obf::markObfGenerated(*Ctor);
  BasicBlock *EB = BasicBlock::Create(C, "entry", Ctor);
  IRBuilder<> CB(EB);

  Value *Mask = ConstantInt::get(I64, 0);
  if (RT.RuntimeMask) {
    AllocaInst *Stk = CB.CreateAlloca(CB.getInt8Ty(), nullptr, "indbr.stk");
    Value *Aslr = CB.CreatePtrToInt(Stk, I64, "indbr.aslr");
    Value *TabAddr = CB.CreatePtrToInt(RT.Table, I64, "indbr.tab");
    llvm::obf::Rng MR = Rng.fork("indbr.mask");
    uint64_t C1 = MR.u64() | 1ull;
    uint64_t C2 = MR.u64() | 1ull;
    Mask = CB.CreateXor(Aslr, ConstantInt::get(I64, C1));
    Mask = CB.CreateMul(Mask, ConstantInt::get(I64, C2));
    Mask = CB.CreateAdd(Mask, TabAddr);
    Mask = CB.CreateXor(Mask, rotl64(CB, Mask, 13));
    Mask = CB.CreateXor(Mask, ConstantInt::get(I64, MR.u64()));
    llvm::obf::Rng CtorRng = Rng.fork("indbr.ctorhide");
    Mask = CB.CreateXor(Mask, llvm::obf::deriveRuntimePtrKey(CB, CtorRng, "indbr.ctor"),
                        "indbr.mask.rt");
    volatileStoreI64(CB, Mask, RT.MaskGV);
  }

  for (unsigned I = 0; I < Total; ++I) {
    const SlotInfo &S = RT.Slots[I];
    Value *SlotPtr = CB.CreateConstInBoundsGEP2_64(RT.TableTy, RT.Table, 0, I);
    Value *Word = volatileLoadI64(CB, SlotPtr, "indbr.ctor.ld");
    if (S.Dest) {
      Word = CB.CreateXor(Word, ConstantInt::get(I64, S.Key));
      if (Level >= 3)
        Word = rotl64(CB, Word, S.Rot);
      if (RT.Stateful)
        Word = CB.CreateXor(
            Word, ConstantInt::get(I64, llvm::obf::stateKeyConst(S.Sout, RT.Mix)));
    }
    if (RT.RuntimeMask)
      Word = CB.CreateXor(Word, Mask);
    volatileStoreI64(CB, Word, SlotPtr);
  }
  CB.CreateRetVoid();
  appendToGlobalCtors(M, Ctor, 0, nullptr);

  return RT;
}

static Value *decodeRelativeTarget(IRBuilder<> &B, Function &F, RelTable &RT,
                                   BasicBlock *Dest, llvm::obf::Rng &SiteRng,
                                   StringRef Tag, const Instruction *SiteTerm = nullptr,
                                   bool FalseEdge = false, Value *LiveSout = nullptr) {
  unsigned Slot = 0;
  bool Found = false;
  if (RT.Stateful && SiteTerm) {
    auto &Map = FalseEdge ? RT.SiteSlot1 : RT.SiteSlot0;
    auto It = Map.find(SiteTerm);
    if (It != Map.end()) {
      Slot = It->second;
      Found = true;
    }
  } else {
    auto It = RT.SlotOf.find(Dest);
    if (It != RT.SlotOf.end()) {
      Slot = It->second;
      Found = true;
    }
  }
  if (!Found)
    return nullptr;
  const SlotInfo &S = RT.Slots[Slot];
  IntegerType *I64 = B.getInt64Ty();

  Value *Idx = obfuscateIndex(B, F, S.Slot, RT.Level, SiteRng);
  Value *SlotPtr = B.CreateInBoundsGEP(RT.TableTy, RT.Table,
                                       {ConstantInt::get(I64, 0), Idx},
                                       (Tag + ".slot").str());
  Value *Enc = volatileLoadI64(B, SlotPtr, (Tag + ".enc").str());
  if (RT.RuntimeMask && RT.MaskGV)
    Enc = B.CreateXor(Enc, volatileLoadI64(B, RT.MaskGV, (Tag + ".mask").str()),
                      (Tag + ".unmask").str());
  if (RT.Stateful && LiveSout) {
    Value *Sk = llvm::obf::stateKeyIR(B, LiveSout, RT.Mix);
    Enc = B.CreateXor(Enc, Sk, (Tag + ".skey").str());
  }
  if (RT.Level >= 3)
    Enc = rotr64(B, Enc, S.Rot);
  Enc = B.CreateXor(Enc, splitConst(B, S.Key, SiteRng, (Tag + ".key").str()),
                    (Tag + ".unkey").str());
  Value *Off = B.CreateSub(Enc, splitConst(B, S.Salt, SiteRng,
                                           (Tag + ".salt").str()),
                           (Tag + ".off").str());
  // Runtime anchor is the function itself: (BB - F) + F. Taking the
  // address of @F is the only PC-relative text reference the body needs.
  Value *Anchor = B.CreatePtrToInt(&F, I64, (Tag + ".anchor").str());
  Value *Addr = B.CreateAdd(Anchor, Off, (Tag + ".addr").str());
  return B.CreateIntToPtr(Addr, PointerType::getUnqual(F.getContext()),
                          (Tag + ".ptr").str());
}

/// Fallback for non-ELF targets that cannot fold intra-function label
/// differences: keep the previous per-site volatile stack-cell decode.
static Value *decodeBlockAddress(IRBuilder<> &B, Function &F,
                                 BasicBlock *Dest, uint64_t Salt,
                                 unsigned Level, unsigned Kind,
                                 GlobalVariable *RuntimeMask, StringRef Tag) {
  if (!Salt)
    Salt = 0xA24BAED4963EE407ull ^ (static_cast<uint64_t>(Level) << 17) ^
           static_cast<uint64_t>(Kind + 1);

  LLVMContext &C = F.getContext();
  Type *I64 = Type::getInt64Ty(C);
  Instruction *IP = &*F.getEntryBlock().getFirstInsertionPt();
  IRBuilder<> EntryB(IP);
  AllocaInst *Cell = EntryB.CreateAlloca(I64, nullptr,
                                         (Tag + ".cell").str());
  llvm::obf::tagObfInst(*Cell, (Tag + ".cell").str());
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
    uint64_t Add = Salt * (Salt | 0x9E37ull) + 0x85EBCA6Bull;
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

static GlobalVariable *getOrCreateFallbackMask(Function &F,
                                               llvm::obf::FuncPassCtx &Ctx,
                                               unsigned Level) {
  if (Level < 2)
    return nullptr;
  Module &M = *F.getParent();
  GlobalVariable *RuntimeMask = M.getGlobalVariable(".obf.indbr.rtmask", true);
  if (RuntimeMask)
    return RuntimeMask;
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
  return RuntimeMask;
}

struct ChainState {
  bool Enabled = false;
  AllocaInst *Slot = nullptr;
  GlobalVariable *SeedGV = nullptr;
  llvm::obf::ChainMixKeys Mix;
  llvm::obf::HardenedSeedBundle Seed;
  llvm::obf::ObfKey64Table Keys;
  llvm::obf::Rng KeyRng;
  DenseMap<BasicBlock *, uint64_t> Expected;
  DenseMap<BasicBlock *, uint64_t> Key;
  DenseMap<BasicBlock *, uint64_t> Sout;
};

static AllocaInst *createI64Slot(Function &F, StringRef Name) {
  IRBuilder<> Entry(llvm::obf::getAllocaIP(F));
  AllocaInst *Slot = Entry.CreateAlloca(Entry.getInt64Ty(), nullptr, Name);
  llvm::obf::tagObfInst(*Slot, Name);
  Slot->setAlignment(Align(8));
  return Slot;
}

static Value *loadChain(IRBuilder<> &B, AllocaInst *Slot, const Twine &Name) {
  LoadInst *L = B.CreateLoad(B.getInt64Ty(), Slot, Name);
  L->setVolatile(true);
  L->setAlignment(Align(8));
  return L;
}

static void storeChain(IRBuilder<> &B, AllocaInst *Slot, Value *V) {
  StoreInst *S = B.CreateStore(V, Slot);
  S->setVolatile(true);
  S->setAlignment(Align(8));
}

static bool blockNeedsChain(const BasicBlock *BB) {
  return BB && !blockIsEH(BB) && !isa<UnreachableInst>(BB->getTerminator());
}

static ChainState buildChainState(Function &F, llvm::obf::Rng &Rng) {
  ChainState CS;
  CS.Enabled = true;
  llvm::obf::Rng MixR = Rng.fork("indbr.mix");
  CS.Mix = llvm::obf::makeChainMixKeys(MixR, 64);
  llvm::obf::Rng SR = Rng.fork("indbr.state");
  for (BasicBlock &BB : F) {
    if (!blockNeedsChain(&BB) && &BB != &F.getEntryBlock())
      continue;
    if (blockIsEH(&BB))
      continue;
    CS.Expected[&BB] = SR.u64() | 1ull;
    CS.Key[&BB] = SR.u64() | 1ull;
    CS.Sout[&BB] =
        llvm::obf::chainMixConst(CS.Expected[&BB], CS.Key[&BB], CS.Mix);
  }

  Module &M = *F.getParent();
  std::string Id = utohexstr(Rng.fork("indbr.seed.id").u64());
  uint64_t EntryExpected = CS.Expected.lookup(&F.getEntryBlock());
  llvm::obf::Rng SeedR = Rng.fork("indbr.seed.shares");
  CS.Seed = llvm::obf::makeHardenedSeedBundle(
      M, EntryExpected, SeedR, ".obf.indbr.s." + Id, ".obf.indbr.sh." + Id);
  CS.SeedGV = CS.Seed.SeedGV;
  markIndBrGlobal(CS.SeedGV);
  markIndBrGlobal(CS.Seed.ShareGV);

  FunctionType *CtorTy = FunctionType::get(Type::getVoidTy(F.getContext()), false);
  Function *Ctor = Function::Create(CtorTy, GlobalValue::PrivateLinkage,
                                    ".obf.indbr.seed." + Id, M);
  Ctor->addFnAttr(Attribute::NoUnwind);
  Ctor->setDSOLocal(true);
  llvm::obf::markObfGenerated(*Ctor);
  BasicBlock *EB = BasicBlock::Create(F.getContext(), "entry", Ctor);
  IRBuilder<> CB(EB);
  Value *Encoded = llvm::obf::emitReconstructEncodedSeed(CB, CS.Seed, "indbr.seed");
  volatileStoreI64(CB, Encoded, CS.SeedGV);
  CB.CreateRetVoid();
  appendToGlobalCtors(M, Ctor, 0, nullptr);

  CS.KeyRng = Rng.fork("indbr.keys");
  CS.Keys.init(M, ".obf.indbr.k." + Id, CS.SeedGV, CS.Seed.EncodedSeed, CS.KeyRng);

  CS.Slot = createI64Slot(F, "indbr.chain.s");
  IRBuilder<> IB(llvm::obf::getAllocaIP(F));
  llvm::obf::Rng IR = Rng.fork("indbr.s0");
  Value *S0 = llvm::obf::emitOpaqueInitialState(IB, F, CS.SeedGV, EntryExpected,
                                                IR, "indbr.s0", &CS.Seed.Poly);
  storeChain(IB, CS.Slot, S0);
  return CS;
}

static Value *emitSout(IRBuilder<> &B, ChainState &CS, BasicBlock *BB) {
  Value *Sin = loadChain(B, CS.Slot, "indbr.sin");
  Value *Key = CS.Keys.materialize(B, CS.Key.lookup(BB), CS.KeyRng, "indbr.kb");
  return llvm::obf::chainMixIR(B, Sin, Key, CS.Mix);
}

static uint64_t edgeFix(const ChainState &CS, BasicBlock *From, BasicBlock *To) {
  uint64_t Sout = CS.Sout.lookup(From);
  uint64_t Exp = CS.Expected.lookup(To);
  if (!CS.Expected.count(To))
    Exp = Sout;
  return Sout ^ Exp;
}

static void reconcileAndStore(IRBuilder<> &B, ChainState &CS, Value *Sout,
                              BasicBlock *From, BasicBlock *TrueDest,
                              BasicBlock *FalseDest, Value *Cond) {
  Value *FixT = CS.Keys.materialize(B, edgeFix(CS, From, TrueDest), CS.KeyRng,
                                    "indbr.fix.t");
  Value *Fix = FixT;
  if (FalseDest && Cond)
    Fix = B.CreateSelect(
        Cond, FixT,
        CS.Keys.materialize(B, edgeFix(CS, From, FalseDest), CS.KeyRng,
                            "indbr.fix.f"),
        "indbr.fix");
  storeChain(B, CS.Slot, B.CreateXor(Sout, Fix, "indbr.srec"));
}

static void retargetPhis(BasicBlock *OldPred, BasicBlock *NewPred,
                         BasicBlock *Succ) {
  for (PHINode &PN : Succ->phis())
    PN.replaceIncomingBlockWith(OldPred, NewPred);
}

static void instrumentPlainTerminator(ChainState &CS, BasicBlock *BB) {
  Instruction *Term = BB->getTerminator();
  if (!Term || isa<IndirectBrInst, ReturnInst, UnreachableInst>(Term))
    return;
  if (blockIsEH(BB))
    return;

  if (auto *SW = dyn_cast<SwitchInst>(Term)) {
    IRBuilder<> B(SW);
    Value *Sout = emitSout(B, CS, BB);
    Value *Fix = CS.Keys.materialize(B, edgeFix(CS, BB, SW->getDefaultDest()),
                                     CS.KeyRng, "indbr.sw.fix0");
    Value *Cond = SW->getCondition();
    for (auto Case : SW->cases()) {
      Value *Hit = B.CreateICmpEQ(Cond, Case.getCaseValue(), "indbr.sw.hit");
      Fix = B.CreateSelect(
          Hit,
          CS.Keys.materialize(B, edgeFix(CS, BB, Case.getCaseSuccessor()),
                              CS.KeyRng, "indbr.sw.fixn"),
          Fix, "indbr.sw.fix");
    }
    storeChain(B, CS.Slot, B.CreateXor(Sout, Fix, "indbr.srec"));
    return;
  }

  if (auto *II = dyn_cast<InvokeInst>(Term)) {
    BasicBlock *Norm = II->getNormalDest();
    if (!Norm || blockIsEH(Norm))
      return;
    BasicBlock *Tramp =
        BasicBlock::Create(BB->getContext(), "indbr.fix", BB->getParent());
    IRBuilder<> TB(Tramp);
    IRBuilder<> B(II);
    Value *Sout = emitSout(B, CS, BB);
    storeChain(B, CS.Slot, Sout);
    Value *Cur = loadChain(TB, CS.Slot, "indbr.sin");
    storeChain(TB, CS.Slot,
               TB.CreateXor(Cur, CS.Keys.materialize(
                                     TB, edgeFix(CS, BB, Norm), CS.KeyRng,
                                     "indbr.inv.fix")));
    TB.CreateBr(Norm);
    retargetPhis(BB, Tramp, Norm);
    II->setNormalDest(Tramp);
    return;
  }

  if (!obfIsBranch(Term))
    return;
  IRBuilder<> B(Term);
  Value *Sout = emitSout(B, CS, BB);
  if (obfIsUnconditionalBranch(Term)) {
    reconcileAndStore(B, CS, Sout, BB, Term->getSuccessor(0), nullptr, nullptr);
  } else {
    reconcileAndStore(B, CS, Sout, BB, Term->getSuccessor(0),
                      Term->getSuccessor(1), obfBranchCondition(Term));
  }
}

} // namespace

PreservedAnalyses IndirectBranchPass::run(Function &F,
                                          FunctionAnalysisManager &AM) {
  if (F.isDeclaration() ||
      (llvm::obf::isObfGenerated(F) && !llvm::obf::isObfExtracted(F)) ||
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

  bool Stateful = false;
  if (!parseStatefulPolicy(*PC, Level, Stateful)) {
    errs() << "[indbr] " << F.getName()
           << ": stateful must be a boolean\n";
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

  ChainState CS;
  DenseMap<const Instruction *, uint64_t> SiteSout;
  if (Stateful) {
    CS = buildChainState(F, Ctx.R);
    for (const BranchSite &S : Sites)
      SiteSout[S.Term] = CS.Sout.lookup(S.Term->getParent());
  }

  const bool UseRelTable = supportsRelativeBlockTable(TI);
  RelTable RT;
  GlobalVariable *RuntimeMask = nullptr;
  if (UseRelTable)
    RT = buildRelativeTable(F, Sites, Level, Ctx.R, Stateful,
                            Stateful ? &SiteSout : nullptr,
                            Stateful ? &CS.Mix : nullptr);
  else
    RuntimeMask = getOrCreateFallbackMask(F, Ctx, Level);

  unsigned Converted = 0;
  SmallPtrSet<BasicBlock *, 32> ConvertedBlocks;
  for (const BranchSite &S : Sites) {
    IRBuilder<> B(S.Term);
    std::string SiteTag = "indbr.site." + std::to_string(Converted);

    Value *LiveSout = nullptr;
    if (Stateful && CS.Slot) {
      LiveSout = emitSout(B, CS, S.Term->getParent());
      reconcileAndStore(B, CS, LiveSout, S.Term->getParent(), S.Succ0, S.Succ1,
                        S.Cond);
    }

    Value *Addr = nullptr;
    if (UseRelTable) {
      llvm::obf::Rng SiteRng = Ctx.R.fork(SiteTag + ".target0");
      Addr = decodeRelativeTarget(B, F, RT, S.Succ0, SiteRng, "indbr", S.Term,
                                  false, LiveSout);
    } else {
      uint64_t Salt0 = Ctx.R.fork(SiteTag + ".target0").u64();
      Addr = decodeBlockAddress(B, F, S.Succ0, Salt0, Level,
                                static_cast<unsigned>(Salt0), RuntimeMask,
                                "indbr");
      if (Stateful && LiveSout && Addr) {
        IRBuilder<> AB(S.Term);
        Value *Raw = AB.CreatePtrToInt(Addr, AB.getInt64Ty());
        Raw = AB.CreateXor(Raw, llvm::obf::stateKeyIR(AB, LiveSout, CS.Mix));
        Raw = AB.CreateXor(
            Raw, ConstantInt::get(AB.getInt64Ty(),
                                  llvm::obf::stateKeyConst(
                                      CS.Sout.lookup(S.Term->getParent()),
                                      CS.Mix)));
        Addr = AB.CreateIntToPtr(Raw, Addr->getType());
      }
    }
    if (!Addr)
      continue;

    SmallVector<BasicBlock *, 2> Dests;
    Dests.push_back(S.Succ0);
    if (S.Succ1) {
      Value *FalseAddr = nullptr;
      if (UseRelTable) {
        llvm::obf::Rng SiteRng = Ctx.R.fork(SiteTag + ".target1");
        FalseAddr = decodeRelativeTarget(B, F, RT, S.Succ1, SiteRng,
                                         "indbr.false", S.Term, true, LiveSout);
      } else {
        uint64_t Salt1 = Ctx.R.fork(SiteTag + ".target1").u64();
        FalseAddr =
            decodeBlockAddress(B, F, S.Succ1, Salt1, Level,
                               static_cast<unsigned>(Salt1), RuntimeMask,
                               "indbr.false");
      }
      if (!FalseAddr)
        continue;
      Addr = B.CreateSelect(S.Cond, Addr, FalseAddr, "indbr.sel");
      if (S.Succ1 != S.Succ0)
        Dests.push_back(S.Succ1);
    }

    IndirectBrInst *IBr = B.CreateIndirectBr(Addr, Dests.size());
    for (BasicBlock *Dest : Dests)
      IBr->addDestination(Dest);
    if (S.Term->getDebugLoc())
      IBr->setDebugLoc(S.Term->getDebugLoc());
    ConvertedBlocks.insert(S.Term->getParent());
    S.Term->eraseFromParent();
    ++Converted;
    ++IndBrConverted;
  }

  if (Stateful && CS.Slot) {
    SmallVector<BasicBlock *, 32> Blocks;
    for (BasicBlock &BB : F)
      Blocks.push_back(&BB);
    for (BasicBlock *BB : Blocks) {
      if (ConvertedBlocks.contains(BB) || blockIsEH(BB))
        continue;
      if (!CS.Expected.count(BB))
        continue;
      instrumentPlainTerminator(CS, BB);
    }
    CS.Keys.finalize(CS.KeyRng);
  }

  if (ObfVerbose)
    errs() << "[indbr] " << F.getName() << ": indirectbr " << Converted
           << " branch(es), encoding="
           << (UseRelTable ? "pic-relative shuffled table"
                           : "per-site stack-cell decode")
           << ", level=" << Level << "\n";

  return Converted || SplitAny ? PreservedAnalyses::none()
                               : PreservedAnalyses::all();
}
