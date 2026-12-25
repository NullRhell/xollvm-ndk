#include "llvm/Transforms/Obfuscator/IndirectCall.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Alignment.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>

using namespace llvm;

#define DEBUG_TYPE "icall"

STATISTIC(ICallConverted, "Number of direct calls converted to indirect calls");

namespace {

constexpr unsigned kPtrBits = 64;
constexpr unsigned kMinTableSlots = 8;
constexpr unsigned kMaxDecoys = 24;

enum DecodeKind : unsigned {
  DK_Xor = 0,
  DK_Add = 1,
  DK_Sub = 2,
  DK_XorAdd = 3,
  DK_RotXor = 4,
  DK_MulAdd = 5,
  DK_RotXorAdd = 6,
  DK_MulXorAdd = 7,
};

struct SlotInfo {
  Function *Target = nullptr;
  unsigned Variant = 0;
  unsigned Rot = 1;
  uint64_t K1 = 0;
  uint64_t K2 = 0;
  uint64_t Mul = 1;
  uint64_t MulInv = 1;
  uint64_t KeySplit = 0;
};

struct DispKeys {
  uint64_t Odd = 1;
  uint64_t Inv = 1;
  uint64_t Add = 0;
  uint64_t Xor = 0;
};

struct TableState {
  std::string Id;
  unsigned Level = 2;
  bool RuntimeInit = false;
  bool RuntimeMask = false;
  bool Relative = true;
  bool ModuleScope = true;
  uint64_t MasterSeed = 0;
  GlobalVariable *Table = nullptr;
  GlobalVariable *KeyTab = nullptr;
  GlobalVariable *AuxTab = nullptr;
  GlobalVariable *CtrlTab = nullptr;
  GlobalVariable *InvTab = nullptr;
  GlobalVariable *IndexMap = nullptr;
  GlobalVariable *MaskGV = nullptr;
  Function *Ctor = nullptr;
  Function *Dispatch = nullptr;
  ArrayType *TableTy = nullptr;
  DispKeys Disp;
  SmallVector<SlotInfo, 32> Slots;
  DenseMap<Function *, unsigned> SlotOf;
};

static uint64_t rotl64(uint64_t X, unsigned R) {
  R &= 63u;
  return R ? ((X << R) | (X >> (64u - R))) : X;
}

static uint64_t modInvOdd64(uint64_t A) {
  uint64_t X = A;
  for (int I = 0; I < 6; ++I)
    X *= 2 - A * X;
  return X;
}

static unsigned effectiveLevel(unsigned Level) {
  if (Level == 0)
    return 2;
  return std::min(Level, 3u);
}

static unsigned variantCount(unsigned Level) {
  if (Level <= 1)
    return 4;
  if (Level == 2)
    return 7;
  return 8;
}

static bool isICallHelper(const Function &F) {
  return F.getName().starts_with("__obf_icall_") ||
         F.getName().starts_with(".obf.icall.");
}

static bool isGeneratedHelper(const Function &F) {
  // Skip transforming helper bodies, but calls *to* other generated helpers
  // such as fw wrappers remain eligible callees.
  return llvm::obf::isObfGenerated(F) || isICallHelper(F);
}

static std::string lowerCopy(std::string S) {
  for (char &Ch : S)
    Ch = static_cast<char>(std::tolower(static_cast<unsigned char>(Ch)));
  return S;
}

static bool parseExternalPolicy(const PassConfig &PC, bool &IncludeExternal) {
  IncludeExternal = false;
  auto It = PC.params.find("external");
  if (It == PC.params.end())
    return true;
  std::string Mode = lowerCopy(It->second);
  if (Mode == "skip" || Mode == "0" || Mode == "false" || Mode == "no" ||
      Mode == "off")
    return true;
  if (Mode == "include" || Mode == "1" || Mode == "true" || Mode == "yes" ||
      Mode == "on") {
    IncludeExternal = true;
    return true;
  }
  return false;
}

static bool parseLoopPolicy(const PassConfig &PC, bool &AllowLoops) {
  AllowLoops = false;
  auto It = PC.params.find("loops");
  if (It == PC.params.end())
    return true;
  std::string Mode = lowerCopy(It->second);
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

static bool parseLocalPolicy(const PassConfig &PC, bool &AllowDSOLocal) {
  AllowDSOLocal = false;
  auto It = PC.params.find("local");
  if (It == PC.params.end())
    return true;
  std::string Mode = lowerCopy(It->second);
  if (Mode == "1" || Mode == "true" || Mode == "yes" || Mode == "on") {
    AllowDSOLocal = true;
    return true;
  }
  return Mode == "0" || Mode == "false" || Mode == "no" || Mode == "off";
}

static bool parseScopePolicy(const PassConfig &PC, bool &ModuleScope) {
  ModuleScope = true; // Shared shuffled table is the icall default.
  auto It = PC.params.find("scope");
  if (It == PC.params.end())
    return true;
  std::string Mode = lowerCopy(It->second);
  if (Mode == "module" || Mode == "mod") {
    ModuleScope = true;
    return true;
  }
  if (Mode == "function" || Mode == "fn") {
    ModuleScope = false;
    return true;
  }
  return false;
}

static bool isEligibleCallee(Function *Callee, bool AllowDSOLocal,
                             bool IncludeExternal) {
  if (!Callee || Callee->isIntrinsic() || isICallHelper(*Callee))
    return false;
  if (Callee->getName().starts_with(".obf.sdec.") ||
      Callee->getName().starts_with(".obf.kdec."))
    return false;
  if (Callee->hasAvailableExternallyLinkage() || Callee->isVarArg())
    return false;
  if (Callee->getAddressSpace() != 0)
    return false;
  if (Callee->isDeclaration())
    return IncludeExternal;
  return Callee->hasLocalLinkage() ||
         Callee->getVisibility() != GlobalValue::DefaultVisibility ||
         (AllowDSOLocal && Callee->isDSOLocal());
}

static bool isEligibleCall(CallBase *CB, bool AllowDSOLocal,
                           bool IncludeExternal) {
  if (!CB || isa<CallBrInst>(CB))
    return false;
  if (!isa<CallInst>(CB) && !isa<InvokeInst>(CB))
    return false;
  if (CB->isInlineAsm() || CB->isMustTailCall())
    return false;

  Function *Callee = CB->getCalledFunction();
  if (!isEligibleCallee(Callee, AllowDSOLocal, IncludeExternal))
    return false;
  if (CB->getFunctionType() != Callee->getFunctionType() ||
      CB->getCallingConv() != Callee->getCallingConv())
    return false;
  if (CB->getFunctionType()->isVarArg() || CB->getType()->isTokenTy())
    return false;
  if (CB->getCalledOperand()->getType()->getPointerAddressSpace() != 0)
    return false;
  return true;
}

static void markICallGlobal(GlobalVariable *G) {
  G->setAlignment(Align(8));
  G->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
  G->setDSOLocal(true);
  G->setMetadata("obf.icall.cell", MDNode::get(G->getContext(), {}));
}

static Function *makeHelper(Module &M, FunctionType *Ty, StringRef Name) {
  Function *F = Function::Create(Ty, GlobalValue::PrivateLinkage, Name, M);
  F->setDSOLocal(true);
  llvm::obf::markObfNoInline(*F);
  F->addFnAttr(Attribute::NoUnwind);
  F->addFnAttr(Attribute::OptimizeNone);
  llvm::obf::markObfGenerated(*F);
  return F;
}

static Function *getOrCreateDecoyStub(Module &M, unsigned Index, uint64_t Salt) {
  const std::string Name =
      (Twine(".obf.icall.stub.") + utohexstr(Salt) + "." + Twine(Index)).str();
  if (Function *Existing = M.getFunction(Name))
    return Existing;
  FunctionType *Ty = FunctionType::get(Type::getVoidTy(M.getContext()), false);
  Function *F = makeHelper(M, Ty, Name);
  BasicBlock *BB = BasicBlock::Create(M.getContext(), "entry", F);
  IRBuilder<> B(BB);
  B.CreateRetVoid();
  return F;
}

static Value *rotlIR(IRBuilder<> &B, Value *V, Value *Amt) {
  IntegerType *I64 = B.getInt64Ty();
  return B.CreateIntrinsic(Intrinsic::fshl, {I64}, {V, V, Amt});
}

static Value *rotrIR(IRBuilder<> &B, Value *V, Value *Amt) {
  IntegerType *I64 = B.getInt64Ty();
  return B.CreateIntrinsic(Intrinsic::fshr, {I64}, {V, V, Amt});
}

static Value *rotlIR(IRBuilder<> &B, Value *V, unsigned R) {
  R &= 63u;
  if (!R)
    return V;
  return rotlIR(B, V, ConstantInt::get(B.getInt64Ty(), R));
}

static Value *rotrIR(IRBuilder<> &B, Value *V, unsigned R) {
  R &= 63u;
  if (!R)
    return V;
  return rotrIR(B, V, ConstantInt::get(B.getInt64Ty(), R));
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

static Value *mbaAdd(IRBuilder<> &B, Value *A, Value *C, const Twine &Name) {
  Value *X = B.CreateXor(A, C);
  Value *Y = B.CreateShl(B.CreateAnd(A, C), ConstantInt::get(B.getInt64Ty(), 1));
  return B.CreateAdd(X, Y, Name);
}

static Value *mbaXor(IRBuilder<> &B, Value *A, Value *C, const Twine &Name) {
  return B.CreateSub(B.CreateOr(A, C), B.CreateAnd(A, C), Name);
}

static Value *splitConst(IRBuilder<> &B, uint64_t K, llvm::obf::Rng &R,
                         const Twine &Name) {
  IntegerType *I64 = B.getInt64Ty();
  unsigned Kind = R.range(3);
  if (Kind == 0) {
    uint64_t A = R.u64();
    return mbaAdd(B, ConstantInt::get(I64, A), ConstantInt::get(I64, K - A),
                  Name);
  }
  if (Kind == 1) {
    uint64_t A = R.u64();
    return mbaXor(B, ConstantInt::get(I64, A), ConstantInt::get(I64, K ^ A),
                  Name);
  }
  uint64_t A = R.u64() | 1ull;
  uint64_t Enc = K * A;
  return B.CreateMul(ConstantInt::get(I64, Enc),
                     ConstantInt::get(I64, modInvOdd64(A)), Name);
}

static AllocaInst *getOpaqueSlot(Function &F, llvm::obf::Rng &R) {
  if (AllocaInst *Existing =
          llvm::obf::findTaggedAlloca(F, "icall.opaque.slot"))
    return Existing;
  IRBuilder<> Entry(&*F.getEntryBlock().getFirstInsertionPt());
  AllocaInst *Slot =
      Entry.CreateAlloca(Entry.getInt64Ty(), nullptr, "icall.opaque.slot");
  llvm::obf::tagObfInst(*Slot, "icall.opaque.slot");
  Slot->setAlignment(Align(8));
  Entry.CreateStore(ConstantInt::get(Entry.getInt64Ty(), R.u64() | 1ull), Slot)
      ->setVolatile(true);
  return Slot;
}

static Value *opaqueZero64(IRBuilder<> &B, Function &F, llvm::obf::Rng &R) {
  IntegerType *I64 = B.getInt64Ty();
  return llvm::obf::opaqueZeroDiverse64(B, R, "icall.op");
}

static Value *obfuscateIndex(IRBuilder<> &B, Function &F, unsigned Slot,
                             unsigned Level, llvm::obf::Rng &R) {
  IntegerType *I64 = B.getInt64Ty();
  Value *Zero = opaqueZero64(B, F, R);
  unsigned Kind = R.range(Level >= 2 ? 4u : 3u);
  Value *Idx = nullptr;
  if (Kind == 0) {
    uint64_t A = (R.u64() & 0xffffull) + 1;
    Idx = B.CreateSub(splitConst(B, static_cast<uint64_t>(Slot) + A, R, "icall.idx.c"),
                      splitConst(B, A, R, "icall.idx.a"), "icall.idx");
  } else if (Kind == 1) {
    uint64_t A = R.u64() & 0xffull;
    uint64_t C = static_cast<uint64_t>(Slot) - A;
    if (static_cast<uint64_t>(Slot) < A) {
      A = 0;
      C = Slot;
    }
    Idx = mbaAdd(B, splitConst(B, A, R, "icall.idx.a"),
                 splitConst(B, C, R, "icall.idx.c"), "icall.idx");
  } else if (Kind == 2) {
    uint64_t Odd = (R.u64() | 1ull) & 0xffffull;
    if (!Odd)
      Odd = 1;
    Idx = B.CreateMul(splitConst(B, static_cast<uint64_t>(Slot) * Odd, R,
                                 "icall.idx.e"),
                      ConstantInt::get(I64, modInvOdd64(Odd)), "icall.idx");
  } else {
    uint64_t Mask = R.u64();
    Idx = mbaXor(B, splitConst(B, static_cast<uint64_t>(Slot) ^ Mask, R,
                               "icall.idx.e"),
                 splitConst(B, Mask, R, "icall.idx.k"), "icall.idx");
  }
  return Level >= 2 ? B.CreateAdd(Idx, Zero, "icall.idx.z")
                    : B.CreateXor(Idx, Zero, "icall.idx.z");
}

static Value *decodeWordIR(IRBuilder<> &B, Value *Enc, const SlotInfo &S,
                           Value *K1, Value *K2, llvm::obf::Rng &SiteRng,
                           unsigned Level) {
  IntegerType *I64 = B.getInt64Ty();
  Value *P = Enc;
  switch (S.Variant) {
  case DK_Xor:
    P = (Level >= 2 && SiteRng.range(2)) ? mbaXor(B, Enc, K1, "icall.dec")
                                         : B.CreateXor(Enc, K1, "icall.dec");
    break;
  case DK_Add:
    P = B.CreateSub(Enc, K1, "icall.dec");
    break;
  case DK_Sub:
    P = B.CreateSub(K1, Enc, "icall.dec");
    break;
  case DK_XorAdd:
    P = B.CreateXor(B.CreateSub(Enc, K2), K1, "icall.dec");
    break;
  case DK_RotXor:
    P = rotrIR(B, B.CreateXor(Enc, K1), S.Rot);
    break;
  case DK_MulAdd:
    P = B.CreateMul(B.CreateSub(Enc, K1), ConstantInt::get(I64, S.MulInv),
                    "icall.dec");
    break;
  case DK_RotXorAdd:
    P = B.CreateXor(rotrIR(B, B.CreateSub(Enc, K2), S.Rot), K1, "icall.dec");
    break;
  default:
    P = B.CreateMul(B.CreateXor(B.CreateSub(Enc, K2), K1),
                    ConstantInt::get(I64, S.MulInv), "icall.dec");
    break;
  }

  unsigned Wrap = SiteRng.range(Level >= 2 ? 4u : 3u);
  if (Wrap == 1) {
    Value *Ts = splitConst(B, SiteRng.u64(), SiteRng, "icall.wrap.t");
    P = B.CreateXor(B.CreateXor(P, Ts), Ts, "icall.wrap");
  } else if (Wrap == 2) {
    Value *Ts = splitConst(B, SiteRng.u64(), SiteRng, "icall.wrap.t");
    P = B.CreateSub(mbaAdd(B, P, Ts, "icall.wrap.a"), Ts, "icall.wrap");
  } else if (Wrap == 3) {
    unsigned R = 1 + SiteRng.range(31);
    P = rotrIR(B, rotlIR(B, P, R), R);
  }
  return P;
}

static Value *encodeWordIR(IRBuilder<> &B, Value *P, const SlotInfo &S) {
  IntegerType *I64 = B.getInt64Ty();
  Value *K1 = ConstantInt::get(I64, S.K1);
  Value *K2 = ConstantInt::get(I64, S.K2);
  switch (S.Variant) {
  case DK_Xor:
    return B.CreateXor(P, K1);
  case DK_Add:
    return B.CreateAdd(P, K1);
  case DK_Sub:
    return B.CreateSub(K1, P);
  case DK_XorAdd:
    return B.CreateAdd(B.CreateXor(P, K1), K2);
  case DK_RotXor:
    return B.CreateXor(rotlIR(B, P, S.Rot), K1);
  case DK_MulAdd:
    return B.CreateAdd(B.CreateMul(P, ConstantInt::get(I64, S.Mul)), K1);
  case DK_RotXorAdd:
    return B.CreateAdd(rotlIR(B, B.CreateXor(P, K1), S.Rot), K2);
  default:
    return B.CreateAdd(
        B.CreateXor(B.CreateMul(P, ConstantInt::get(I64, S.Mul)), K1), K2);
  }
}

static Constant *encodeRelConst(Constant *Rel, const SlotInfo &S) {
  IntegerType *I64 = cast<IntegerType>(Rel->getType());
  auto *K1 = ConstantInt::get(I64, S.K1);
  auto *K2 = ConstantInt::get(I64, S.K2);
  switch (S.Variant) {
  case DK_Xor:
    return ConstantExpr::getXor(Rel, K1);
  case DK_Add:
    return ConstantExpr::getAdd(Rel, K1);
  case DK_Sub:
    return ConstantExpr::getSub(K1, Rel);
  default:
    return ConstantExpr::getAdd(ConstantExpr::getXor(Rel, K1), K2);
  }
}

static SlotInfo makeSlot(Function *Target, unsigned Index, unsigned Level,
                         llvm::obf::Rng &TableRng) {
  llvm::obf::Rng SR = TableRng.fork(static_cast<uint64_t>(Index) + 1);
  SlotInfo S;
  S.Target = Target;
  S.Variant = SR.range(variantCount(Level));
  S.Rot = 1 + SR.range(31);
  S.K1 = SR.u64();
  S.K2 = SR.u64();
  if (!S.K1)
    S.K1 = 0xd6e8feb86659fd93ull;
  if (!S.K2)
    S.K2 = 0xa0761d6478bd642full;
  S.Mul = SR.u64() | 1ull;
  S.MulInv = modInvOdd64(S.Mul);
  S.KeySplit = SR.u64();
  return S;
}

static GlobalVariable *makeI64Array(Module &M, unsigned N, StringRef Name,
                                    bool Constant, ArrayType *&TyOut) {
  IntegerType *I64 = Type::getInt64Ty(M.getContext());
  ArrayType *Ty = ArrayType::get(I64, N);
  TyOut = Ty;
  auto *G = new GlobalVariable(M, Ty, Constant, GlobalValue::PrivateLinkage,
                               ConstantAggregateZero::get(Ty), Name);
  markICallGlobal(G);
  return G;
}

static std::string tableIdFor(Function *Fn, bool ModuleScope,
                              uint64_t MasterSeed) {
  llvm::obf::Rng R(llvm::obf::deriveSeed(
      MasterSeed, ModuleScope ? "icall.table.module"
                              : (Twine("icall.table.fn.") + Fn->getName()).str()));
  return utohexstr(R.u64());
}

static DispKeys makeDispKeys(uint64_t MasterSeed, StringRef Id) {
  llvm::obf::Rng DR(llvm::obf::deriveSeed(
      MasterSeed, (Twine("icall.disp.") + Id).str()));
  DispKeys K;
  K.Odd = DR.u64() | 1ull;
  K.Inv = modInvOdd64(K.Odd);
  K.Add = DR.u64();
  K.Xor = DR.u64();
  return K;
}

static void modulePolicy(Module &M, const ObfuscationAnnotationCache &Ann,
                         unsigned &MaxLevel, bool &NeedRuntime) {
  MaxLevel = 0;
  NeedRuntime = false;
  bool Any = false;
  for (Function &F : M) {
    if (F.isDeclaration() || isGeneratedHelper(F) ||
        F.hasFnAttribute(Attribute::Naked))
      continue;
    auto PC = Ann.getConfig(F).getPassConfig("icall");
    if (!PC || !PC->enabled)
      continue;
    IndirectSiteConfig Cfg = IndirectSiteConfig::fromPassConfig(*PC, "icall");
    if (!Cfg.enable || Cfg.prob <= 0)
      continue;
    Any = true;
    unsigned L = effectiveLevel(Cfg.level);
    MaxLevel = std::max(MaxLevel, L);
    bool Inc = false;
    parseExternalPolicy(*PC, Inc);
    if (L >= 2 || Inc)
      NeedRuntime = true;
  }
  if (!Any)
    MaxLevel = 2;
}

static void collectDefinedDecoys(Module &M, const DenseSet<Function *> &Used,
                                 SmallVectorImpl<Function *> &Out) {
  for (Function &F : M) {
    if (F.isDeclaration() || isGeneratedHelper(F) || F.isIntrinsic())
      continue;
    if (F.getAddressSpace() != 0 || Used.contains(&F))
      continue;
    Out.push_back(&F);
  }
}

static void emitDispatcher(Module &M, TableState &TS) {
  LLVMContext &C = M.getContext();
  IntegerType *I64 = Type::getInt64Ty(C);
  FunctionType *DispTy =
      FunctionType::get(PointerType::getUnqual(C), {I64}, false);
  TS.Dispatch = makeHelper(M, DispTy, ".obf.icall.dispatch." + TS.Id);
  BasicBlock *Entry = BasicBlock::Create(C, "entry", TS.Dispatch);
  IRBuilder<> B(Entry);
  Value *Token = TS.Dispatch->getArg(0);
  Value *T = B.CreateXor(Token, ConstantInt::get(I64, TS.Disp.Xor));
  T = B.CreateSub(T, ConstantInt::get(I64, TS.Disp.Add));
  Value *Logical = B.CreateMul(T, ConstantInt::get(I64, TS.Disp.Inv), "icall.d.log");

  ArrayType *IdxTy = cast<ArrayType>(TS.IndexMap->getValueType());
  Value *MapPtr = B.CreateInBoundsGEP(IdxTy, TS.IndexMap,
                                      {B.getInt64(0), Logical}, "icall.d.map");
  Value *Mapped = volatileLoadI64(B, MapPtr, "icall.d.menc");
  // IndexMap stores physical slot xor salt; salt is recovered from Ctrl high
  // bits written at table build. We store the physical index xor a per-slot
  // salt in IndexMap, and the salt in InvTab's unused companion... simpler:
  // IndexMap holds the physical index already xor 0 after we store plaintext
  // indices encoded with Disp.Xor. Decode: mapped ^ Disp.Xor.
  Value *Idx = B.CreateXor(Mapped, ConstantInt::get(I64, TS.Disp.Xor),
                           "icall.d.idx");

  Value *SlotPtr =
      B.CreateInBoundsGEP(TS.TableTy, TS.Table, {B.getInt64(0), Idx});
  Value *Enc = volatileLoadI64(B, SlotPtr, "icall.d.enc");
  if (TS.RuntimeMask && TS.MaskGV)
    Enc = B.CreateXor(Enc, volatileLoadI64(B, TS.MaskGV, "icall.d.mask"));

  ArrayType *KeyTy = cast<ArrayType>(TS.KeyTab->getValueType());
  ArrayType *AuxTy = cast<ArrayType>(TS.AuxTab->getValueType());
  ArrayType *CtrlTy = cast<ArrayType>(TS.CtrlTab->getValueType());
  ArrayType *InvTy = cast<ArrayType>(TS.InvTab->getValueType());
  Value *K1 = volatileLoadI64(
      B, B.CreateInBoundsGEP(KeyTy, TS.KeyTab, {B.getInt64(0), Idx}),
      "icall.d.k1");
  Value *K2 = volatileLoadI64(
      B, B.CreateInBoundsGEP(AuxTy, TS.AuxTab, {B.getInt64(0), Idx}),
      "icall.d.k2");
  Value *CtrlW = volatileLoadI64(
      B, B.CreateInBoundsGEP(CtrlTy, TS.CtrlTab, {B.getInt64(0), Idx}),
      "icall.d.cw");
  Value *MulInv = volatileLoadI64(
      B, B.CreateInBoundsGEP(InvTy, TS.InvTab, {B.getInt64(0), Idx}),
      "icall.d.inv");
  Value *Variant = B.CreateAnd(CtrlW, ConstantInt::get(I64, 7));
  Value *Rot = B.CreateAnd(B.CreateLShr(CtrlW, ConstantInt::get(I64, 8)),
                           ConstantInt::get(I64, 63));

  Value *DecXor = B.CreateXor(Enc, K1);
  Value *DecAdd = B.CreateSub(Enc, K1);
  Value *DecSub = B.CreateSub(K1, Enc);
  Value *DecXorAdd = B.CreateXor(B.CreateSub(Enc, K2), K1);
  Value *DecRotXor = rotrIR(B, DecXor, Rot);
  Value *DecMul = B.CreateMul(B.CreateSub(Enc, K1), MulInv);
  Value *DecRotXorAdd = B.CreateXor(rotrIR(B, B.CreateSub(Enc, K2), Rot), K1);
  Value *DecMulXorAdd =
      B.CreateMul(B.CreateXor(B.CreateSub(Enc, K2), K1), MulInv);

  Value *P = DecXor;
  auto Pick = [&](unsigned V, Value *Cand) {
    P = B.CreateSelect(B.CreateICmpEQ(Variant, ConstantInt::get(I64, V)), Cand,
                       P);
  };
  Pick(DK_Add, DecAdd);
  Pick(DK_Sub, DecSub);
  Pick(DK_XorAdd, DecXorAdd);
  Pick(DK_RotXor, DecRotXor);
  Pick(DK_MulAdd, DecMul);
  Pick(DK_RotXorAdd, DecRotXorAdd);
  Pick(DK_MulXorAdd, DecMulXorAdd);

  if (TS.Relative) {
    Value *Base = B.CreatePtrToInt(SlotPtr, I64);
    P = B.CreateAdd(Base, P);
  }
  B.CreateRet(B.CreateIntToPtr(P, PointerType::getUnqual(C)));
}

static TableState buildTable(Module &M, Function &Owner, bool ModuleScope,
                             unsigned Level, bool RuntimeInit, bool RuntimeMask,
                             uint64_t MasterSeed,
                             const ObfuscationAnnotationCache &Ann) {
  TableState TS;
  TS.ModuleScope = ModuleScope;
  TS.Level = Level;
  TS.RuntimeInit = RuntimeInit;
  TS.RuntimeMask = RuntimeMask;
  TS.Relative = !RuntimeInit;
  TS.MasterSeed = MasterSeed;
  TS.Id = tableIdFor(&Owner, ModuleScope, MasterSeed);
  TS.Disp = makeDispKeys(MasterSeed, TS.Id);

  llvm::obf::Rng TableRng(llvm::obf::deriveSeed(
      MasterSeed, (Twine("icall.layout.") + TS.Id).str()));

  DenseSet<Function *> Real;
  SmallVector<Function *, 32> Reals;
  auto considerFn = [&](Function &Caller) {
    auto PC = Ann.getConfig(Caller).getPassConfig("icall");
    bool AllowDSOLocal = false;
    bool IncludeExternal = false;
    if (PC) {
      parseLocalPolicy(*PC, AllowDSOLocal);
      parseExternalPolicy(*PC, IncludeExternal);
    }
    for (BasicBlock &BB : Caller) {
      for (Instruction &I : BB) {
        auto *CB = dyn_cast<CallBase>(&I);
        Function *Callee = CB ? CB->getCalledFunction() : nullptr;
        if (!isEligibleCall(CB, AllowDSOLocal, IncludeExternal))
          continue;
        if (Real.insert(Callee).second)
          Reals.push_back(Callee);
      }
    }
  };

  if (ModuleScope) {
    for (Function &Fn : M) {
      if (Fn.isDeclaration() || isGeneratedHelper(Fn))
        continue;
      auto PC = Ann.getConfig(Fn).getPassConfig("icall");
      if (!PC || !PC->enabled)
        continue;
      considerFn(Fn);
    }
  } else {
    considerFn(Owner);
  }

  SmallVector<Function *, 32> DecoyPool;
  collectDefinedDecoys(M, Real, DecoyPool);
  TableRng.shuffle(
      MutableArrayRef<Function *>(DecoyPool.data(), DecoyPool.size()));

  unsigned WantDecoys = 3 + TableRng.range(6);
  if (Level >= 2)
    WantDecoys += 2;
  if (Level >= 3)
    WantDecoys += 2;
  WantDecoys = std::min(WantDecoys, kMaxDecoys);

  SmallVector<Function *, 48> Entries(Reals.begin(), Reals.end());
  unsigned Added = 0;
  for (Function *D : DecoyPool) {
    if (Added >= WantDecoys)
      break;
    Entries.push_back(D);
    ++Added;
  }
  while (Entries.size() < kMinTableSlots || Added < 2)
    Entries.push_back(getOrCreateDecoyStub(M, Added++, TableRng.u64()));

  TableRng.shuffle(MutableArrayRef<Function *>(Entries.data(), Entries.size()));

  TS.Slots.resize(Entries.size());
  for (unsigned I = 0, E = Entries.size(); I != E; ++I) {
    TS.Slots[I] = makeSlot(Entries[I], I, Level, TableRng);
    TS.SlotOf[Entries[I]] = I;
  }

  ArrayType *KeyTy = nullptr, *AuxTy = nullptr;
  TS.Table = makeI64Array(M, Entries.size(), ".obf.icall.t." + TS.Id,
                          /*Constant=*/!RuntimeInit, TS.TableTy);
  TS.KeyTab = makeI64Array(M, Entries.size(), ".obf.icall.k." + TS.Id, true, KeyTy);
  TS.AuxTab = makeI64Array(M, Entries.size(), ".obf.icall.a." + TS.Id, true, AuxTy);

  IntegerType *I64 = Type::getInt64Ty(M.getContext());
  SmallVector<Constant *, 48> KeyInit, AuxInit, TabInit;
  for (unsigned I = 0, E = TS.Slots.size(); I != E; ++I) {
    const SlotInfo &S = TS.Slots[I];
    if (Level >= 3) {
      KeyInit.push_back(ConstantInt::get(I64, S.K1));
      AuxInit.push_back(ConstantInt::get(I64, S.K2));
    } else {
      KeyInit.push_back(ConstantInt::get(I64, S.K1 ^ S.KeySplit));
      AuxInit.push_back(ConstantInt::get(I64, S.K2 ^ rotl64(S.KeySplit, 7)));
    }
    if (!RuntimeInit && S.Target && !S.Target->isDeclaration()) {
      Constant *SlotPtr = ConstantExpr::getInBoundsGetElementPtr(
          TS.TableTy, TS.Table,
          ArrayRef<Constant *>{ConstantInt::get(I64, 0),
                               ConstantInt::get(I64, I)});
      Constant *Rel = ConstantExpr::getSub(
          ConstantExpr::getPtrToInt(S.Target, I64),
          ConstantExpr::getPtrToInt(SlotPtr, I64));
      TabInit.push_back(encodeRelConst(Rel, S));
    } else {
      TabInit.push_back(ConstantInt::get(I64, 0));
    }
  }
  TS.KeyTab->setInitializer(ConstantArray::get(KeyTy, KeyInit));
  TS.AuxTab->setInitializer(ConstantArray::get(AuxTy, AuxInit));
  if (!RuntimeInit)
    TS.Table->setInitializer(ConstantArray::get(TS.TableTy, TabInit));

  if (Level >= 3) {
    ArrayType *IdxTy = nullptr, *CtrlTy = nullptr, *InvTy = nullptr;
    TS.IndexMap = makeI64Array(M, Entries.size(), ".obf.icall.i." + TS.Id, true,
                               IdxTy);
    TS.CtrlTab = makeI64Array(M, Entries.size(), ".obf.icall.c." + TS.Id, true,
                              CtrlTy);
    TS.InvTab = makeI64Array(M, Entries.size(), ".obf.icall.v." + TS.Id, true,
                             InvTy);
    SmallVector<Constant *, 48> IdxInit, CtrlInit, InvInit;
    for (unsigned I = 0, E = TS.Slots.size(); I != E; ++I) {
      const SlotInfo &S = TS.Slots[I];
      // Logical index I maps to physical index I; the table itself is already
      // shuffled. The stored value is still encoded so a linear dump is not a
      // naked slot list.
      IdxInit.push_back(
          ConstantInt::get(I64, static_cast<uint64_t>(I) ^ TS.Disp.Xor));
      CtrlInit.push_back(ConstantInt::get(
          I64, (static_cast<uint64_t>(S.Variant) & 7ull) |
                   ((static_cast<uint64_t>(S.Rot) & 63ull) << 8)));
      InvInit.push_back(ConstantInt::get(I64, S.MulInv));
    }
    TS.IndexMap->setInitializer(ConstantArray::get(IdxTy, IdxInit));
    TS.CtrlTab->setInitializer(ConstantArray::get(CtrlTy, CtrlInit));
    TS.InvTab->setInitializer(ConstantArray::get(InvTy, InvInit));
  }

  if (RuntimeInit) {
    FunctionType *CtorTy =
        FunctionType::get(Type::getVoidTy(M.getContext()), false);
    TS.Ctor = makeHelper(M, CtorTy, ".obf.icall.ctor." + TS.Id);
    BasicBlock *BB = BasicBlock::Create(M.getContext(), "entry", TS.Ctor);
    IRBuilder<> B(BB);

    llvm::obf::Rng CtorRng(llvm::obf::deriveSeed(
        MasterSeed, (Twine("icall.ctorhide.") + TS.Id).str()));
    Value *RtKey = llvm::obf::deriveRuntimePtrKey(B, CtorRng, "icall.ctor");
    Type *PtrTy = PointerType::getUnqual(M.getContext());
    ArrayType *RawTy = ArrayType::get(PtrTy, TS.Slots.size());
    SmallVector<Constant *, 32> RawInit;
    for (const SlotInfo &S : TS.Slots)
      RawInit.push_back(S.Target);
    auto *RawGV = new GlobalVariable(
        M, RawTy, /*isConstant=*/true, GlobalValue::PrivateLinkage,
        ConstantArray::get(RawTy, RawInit), ".obf.icall.raw." + TS.Id);
    RawGV->setAlignment(Align(8));

    Value *Mask = ConstantInt::get(I64, 0);
    if (RuntimeMask) {
      TS.MaskGV = new GlobalVariable(
          M, I64, /*isConstant=*/false, GlobalValue::PrivateLinkage,
          ConstantInt::get(I64, 0), ".obf.icall.m." + TS.Id);
      markICallGlobal(TS.MaskGV);

      AllocaInst *Stk = B.CreateAlloca(B.getInt8Ty(), nullptr, "icall.stk");
      Value *Aslr = B.CreatePtrToInt(Stk, I64, "icall.aslr");
      Value *TabAddr = B.CreatePtrToInt(TS.Table, I64, "icall.tab");
      llvm::obf::Rng MR(llvm::obf::deriveSeed(
          MasterSeed, (Twine("icall.mask.") + TS.Id).str()));
      uint64_t C1 = MR.u64() | 1ull;
      uint64_t C2 = MR.u64() | 1ull;
      Mask = B.CreateXor(Aslr, ConstantInt::get(I64, C1));
      Mask = B.CreateMul(Mask, ConstantInt::get(I64, C2));
      Mask = B.CreateAdd(Mask, TabAddr);
      Mask = B.CreateXor(Mask, rotlIR(B, Mask, 13));
      Mask = B.CreateXor(Mask, ConstantInt::get(I64, MR.u64()));
      Mask = B.CreateXor(Mask, RtKey, "icall.mask.rt");
      volatileStoreI64(B, Mask, TS.MaskGV);
    }

    for (unsigned I = 0, E = TS.Slots.size(); I != E; ++I) {
      const SlotInfo &S = TS.Slots[I];
      Value *RawSlot = B.CreateConstInBoundsGEP2_64(RawTy, RawGV, 0, I);
      LoadInst *RawLd = B.CreateLoad(PtrTy, RawSlot, "icall.ctor.raw");
      RawLd->setVolatile(true);
      Value *P = B.CreatePtrToInt(RawLd, I64, "icall.ctor.p");
      P = B.CreateAdd(P, llvm::obf::opaqueZeroDiverse64(B, CtorRng, "icall.pz"),
                      "icall.ctor.pz");
      Value *Enc = encodeWordIR(B, P, S);
      if (RuntimeMask)
        Enc = B.CreateXor(Enc, Mask);
      volatileStoreI64(
          B, Enc, B.CreateConstInBoundsGEP2_64(TS.TableTy, TS.Table, 0, I));
    }
    B.CreateRetVoid();
    appendToGlobalCtors(M, TS.Ctor, /*Priority=*/0, nullptr);
  }

  if (Level >= 3)
    emitDispatcher(M, TS);

  return TS;
}

static void storeMeta(TableState &TS) {
  LLVMContext &C = TS.Table->getContext();
  IntegerType *I32 = Type::getInt32Ty(C);
  IntegerType *I64 = Type::getInt64Ty(C);
  TS.Table->setMetadata(
      "obf.icall.meta",
      MDNode::get(C, {ConstantAsMetadata::get(ConstantInt::get(I32, TS.Level)),
                      ConstantAsMetadata::get(
                          ConstantInt::get(I32, TS.ModuleScope ? 1 : 0)),
                      ConstantAsMetadata::get(ConstantInt::get(I64, TS.MasterSeed)),
                      ConstantAsMetadata::get(ConstantInt::get(I64, TS.Disp.Odd)),
                      ConstantAsMetadata::get(ConstantInt::get(I64, TS.Disp.Inv)),
                      ConstantAsMetadata::get(ConstantInt::get(I64, TS.Disp.Add)),
                      ConstantAsMetadata::get(ConstantInt::get(I64, TS.Disp.Xor))}));
  SmallVector<Metadata *, 48> Ops;
  for (const SlotInfo &S : TS.Slots) {
    Ops.push_back(MDNode::get(
        C, {ValueAsMetadata::get(S.Target),
            ConstantAsMetadata::get(ConstantInt::get(I32, S.Variant)),
            ConstantAsMetadata::get(ConstantInt::get(I32, S.Rot)),
            ConstantAsMetadata::get(ConstantInt::get(I64, S.K1)),
            ConstantAsMetadata::get(ConstantInt::get(I64, S.K2)),
            ConstantAsMetadata::get(ConstantInt::get(I64, S.Mul)),
            ConstantAsMetadata::get(ConstantInt::get(I64, S.MulInv)),
            ConstantAsMetadata::get(ConstantInt::get(I64, S.KeySplit))}));
  }
  TS.Table->setMetadata("obf.icall.slots", MDNode::get(C, Ops));
}

static TableState loadExisting(Module &M, StringRef Id) {
  TableState TS;
  TS.Id = Id.str();
  TS.Table = M.getGlobalVariable((".obf.icall.t." + TS.Id), true);
  TS.KeyTab = M.getGlobalVariable((".obf.icall.k." + TS.Id), true);
  TS.AuxTab = M.getGlobalVariable((".obf.icall.a." + TS.Id), true);
  TS.IndexMap = M.getGlobalVariable((".obf.icall.i." + TS.Id), true);
  TS.CtrlTab = M.getGlobalVariable((".obf.icall.c." + TS.Id), true);
  TS.InvTab = M.getGlobalVariable((".obf.icall.v." + TS.Id), true);
  TS.MaskGV = M.getGlobalVariable((".obf.icall.m." + TS.Id), true);
  TS.Dispatch = M.getFunction(".obf.icall.dispatch." + TS.Id);
  TS.Ctor = M.getFunction(".obf.icall.ctor." + TS.Id);
  if (TS.Table)
    TS.TableTy = cast<ArrayType>(TS.Table->getValueType());
  TS.RuntimeMask = TS.MaskGV != nullptr;
  TS.RuntimeInit = TS.Ctor != nullptr;
  TS.Relative = !TS.RuntimeInit;
  if (!TS.Table)
    return TS;
  if (MDNode *MD = TS.Table->getMetadata("obf.icall.meta")) {
    if (MD->getNumOperands() >= 7) {
      TS.Level = mdconst::extract<ConstantInt>(MD->getOperand(0))->getZExtValue();
      TS.ModuleScope =
          mdconst::extract<ConstantInt>(MD->getOperand(1))->getZExtValue() != 0;
      TS.MasterSeed =
          mdconst::extract<ConstantInt>(MD->getOperand(2))->getZExtValue();
      TS.Disp.Odd =
          mdconst::extract<ConstantInt>(MD->getOperand(3))->getZExtValue();
      TS.Disp.Inv =
          mdconst::extract<ConstantInt>(MD->getOperand(4))->getZExtValue();
      TS.Disp.Add =
          mdconst::extract<ConstantInt>(MD->getOperand(5))->getZExtValue();
      TS.Disp.Xor =
          mdconst::extract<ConstantInt>(MD->getOperand(6))->getZExtValue();
    }
  }
  if (MDNode *Slots = TS.Table->getMetadata("obf.icall.slots")) {
    TS.Slots.resize(Slots->getNumOperands());
    for (unsigned I = 0, E = Slots->getNumOperands(); I != E; ++I) {
      auto *Node = dyn_cast<MDNode>(Slots->getOperand(I));
      if (!Node || Node->getNumOperands() < 8)
        continue;
      SlotInfo S;
      if (auto *VM = dyn_cast<ValueAsMetadata>(Node->getOperand(0)))
        S.Target = dyn_cast<Function>(VM->getValue());
      S.Variant =
          mdconst::extract<ConstantInt>(Node->getOperand(1))->getZExtValue();
      S.Rot = mdconst::extract<ConstantInt>(Node->getOperand(2))->getZExtValue();
      S.K1 = mdconst::extract<ConstantInt>(Node->getOperand(3))->getZExtValue();
      S.K2 = mdconst::extract<ConstantInt>(Node->getOperand(4))->getZExtValue();
      S.Mul = mdconst::extract<ConstantInt>(Node->getOperand(5))->getZExtValue();
      S.MulInv =
          mdconst::extract<ConstantInt>(Node->getOperand(6))->getZExtValue();
      S.KeySplit =
          mdconst::extract<ConstantInt>(Node->getOperand(7))->getZExtValue();
      TS.Slots[I] = S;
      if (S.Target)
        TS.SlotOf[S.Target] = I;
    }
  }
  return TS;
}

static TableState getOrCreateTable(Module &M, Function &F, bool ModuleScope,
                                   unsigned Level, uint64_t MasterSeed,
                                   const ObfuscationAnnotationCache &Ann) {
  std::string Id = tableIdFor(&F, ModuleScope, MasterSeed);
  if (M.getGlobalVariable(".obf.icall.t." + Id, true))
    return loadExisting(M, Id);

  // ELF cannot encode XOR/rotate of a relocatable difference in a static
  // initializer, so every level fills the table from an .init_array ctor.
  // Level 1 writes build-time encodings only; levels 2/3 also apply the
  // runtime ASLR mask. external=include always needs the constructor.
  bool RuntimeInit = true;
  bool RuntimeMask = Level >= 2;
  if (ModuleScope) {
    unsigned MaxLevel = Level;
    bool NeedRuntime = false;
    modulePolicy(M, Ann, MaxLevel, NeedRuntime);
    Level = std::max(Level, MaxLevel);
    RuntimeMask = NeedRuntime || Level >= 2;
  } else {
    auto PC = Ann.getConfig(F).getPassConfig("icall");
    bool Inc = false;
    if (PC)
      parseExternalPolicy(*PC, Inc);
    RuntimeMask = Level >= 2 || Inc;
  }

  TableState TS = buildTable(M, F, ModuleScope, Level, RuntimeInit, RuntimeMask,
                             MasterSeed, Ann);
  storeMeta(TS);
  return TS;
}

static Value *emitDecodeAtSite(IRBuilder<> &B, Function &F, TableState &TS,
                               Function &Callee, llvm::obf::Rng &SiteRng) {
  auto It = TS.SlotOf.find(&Callee);
  if (It == TS.SlotOf.end() || It->second >= TS.Slots.size())
    return nullptr;
  unsigned Slot = It->second;
  const SlotInfo &S = TS.Slots[Slot];
  IntegerType *I64 = B.getInt64Ty();
  Value *Idx = obfuscateIndex(B, F, Slot, TS.Level, SiteRng);

  Value *SlotPtr = B.CreateInBoundsGEP(TS.TableTy, TS.Table,
                                       {ConstantInt::get(I64, 0), Idx},
                                       "icall.slot");
  Value *Enc = volatileLoadI64(B, SlotPtr, "icall.enc");
  if (TS.RuntimeMask && TS.MaskGV)
    Enc = B.CreateXor(Enc, volatileLoadI64(B, TS.MaskGV, "icall.mask"),
                      "icall.unmask");

  ArrayType *KeyTy = cast<ArrayType>(TS.KeyTab->getValueType());
  ArrayType *AuxTy = cast<ArrayType>(TS.AuxTab->getValueType());
  Value *K1s = volatileLoadI64(
      B, B.CreateInBoundsGEP(KeyTy, TS.KeyTab, {ConstantInt::get(I64, 0), Idx}),
      "icall.k1s");
  Value *K2s = volatileLoadI64(
      B, B.CreateInBoundsGEP(AuxTy, TS.AuxTab, {ConstantInt::get(I64, 0), Idx}),
      "icall.k2s");
  // buildTable() only XOR-splits K1/K2 with KeySplit for Level < 3 (Level >= 3
  // normally decodes through TS.Dispatch instead of this function, and stores
  // the raw, unsplit keys). emitDecodeAtSite() is also reached as the Level
  // >= 3 fallback when TS.Dispatch is null (see lowerCallSite()), so it must
  // mirror that same condition here -- unconditionally un-splitting would
  // corrupt an already-raw key and decode the wrong call target.
  Value *K1 = TS.Level < 3
      ? B.CreateXor(K1s, splitConst(B, S.KeySplit, SiteRng, "icall.ks1"), "icall.k1")
      : K1s;
  Value *K2 = TS.Level < 3
      ? B.CreateXor(K2s, splitConst(B, rotl64(S.KeySplit, 7), SiteRng, "icall.ks2"), "icall.k2")
      : K2s;

  Value *P = decodeWordIR(B, Enc, S, K1, K2, SiteRng, TS.Level);
  if (TS.Relative) {
    Value *Base = B.CreatePtrToInt(SlotPtr, I64, "icall.base");
    P = B.CreateAdd(Base, P, "icall.addr");
  }
  return P;
}

static bool lowerCallSite(CallBase &CB, Function &Callee, TableState &TS,
                          llvm::obf::Rng &SiteRng) {
  Function &F = *CB.getFunction();
  IRBuilder<> B(&CB);
  Value *Addr = nullptr;

  if (TS.Level >= 3 && TS.Dispatch) {
    auto It = TS.SlotOf.find(&Callee);
    if (It == TS.SlotOf.end())
      return false;
    Value *Idx = obfuscateIndex(B, F, It->second, TS.Level, SiteRng);
    IntegerType *I64 = B.getInt64Ty();
    Value *Tok = B.CreateMul(Idx, ConstantInt::get(I64, TS.Disp.Odd));
    Tok = B.CreateAdd(Tok, ConstantInt::get(I64, TS.Disp.Add));
    Tok = B.CreateXor(Tok, ConstantInt::get(I64, TS.Disp.Xor), "icall.tok");
    CallInst *Resolved = B.CreateCall(TS.Dispatch, {Tok}, "icall.disp");
    Resolved->setCallingConv(CallingConv::C);
    Addr = B.CreatePtrToInt(Resolved, I64, "icall.addr");
  } else {
    Addr = emitDecodeAtSite(B, F, TS, Callee, SiteRng);
    if (!Addr)
      return false;
  }

  auto *CallPtrTy = cast<PointerType>(CB.getCalledOperand()->getType());
  Value *Decoded = B.CreateIntToPtr(Addr, CallPtrTy, "icall.target");
  CB.setCalledOperand(Decoded);
  return true;
}

} // namespace

PreservedAnalyses IndirectCallPass::run(Function &F,
                                        FunctionAnalysisManager &AM) {
  if (F.isDeclaration() ||
      (llvm::obf::isObfGenerated(F) && !llvm::obf::isObfExtracted(F)) ||
      F.hasFnAttribute(Attribute::Naked) || isICallHelper(F))
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx Ctx(F, AM, "icall");
  auto PC = Ctx.OC.getPassConfig("icall");
  if (!PC || !PC->enabled)
    return PreservedAnalyses::all();

  IndirectSiteConfig Cfg = IndirectSiteConfig::fromPassConfig(*PC, "icall");
  if (!Cfg.validate("icall")) {
    llvm::obf::recordObfPassSkip(*AM.getResult<FunctionObfContextAnalysis>(F),
                                 "icall", "invalid_config");
    return PreservedAnalyses::all();
  }
  if (!Cfg.enable || Cfg.prob <= 0)
    return PreservedAnalyses::all();

  bool AllowDSOLocal = false;
  if (!parseLocalPolicy(*PC, AllowDSOLocal)) {
    errs() << "[icall] " << F.getName() << ": local must be true or false\n";
    return PreservedAnalyses::all();
  }

  bool IncludeExternal = false;
  if (!parseExternalPolicy(*PC, IncludeExternal)) {
    errs() << "[icall] " << F.getName()
           << ": external must be include or skip\n";
    return PreservedAnalyses::all();
  }

  if (PC->params.count("mode") || PC->params.count("cache")) {
    if (ObfVerbose)
      errs() << "[icall] " << F.getName()
             << ": legacy mode/cache parameters are ignored; "
                "the current backend is always the shuffled encoded table\n";
  }

  bool AllowLoops = false;
  if (!parseLoopPolicy(*PC, AllowLoops)) {
    errs() << "[icall] " << F.getName() << ": loops must be skip or include\n";
    return PreservedAnalyses::all();
  }

  bool ModuleScope = true;
  if (!parseScopePolicy(*PC, ModuleScope)) {
    errs() << "[icall] " << F.getName()
           << ": scope must be function or module\n";
    return PreservedAnalyses::all();
  }

  Module &M = *F.getParent();
  const DataLayout &DL = M.getDataLayout();
  Triple TT(M.getTargetTriple());
  if (!TT.isOSBinFormatELF()) {
    if (ObfVerbose)
      errs() << "[icall] " << F.getName()
             << ": encoded call tables require an ELF target\n";
    return PreservedAnalyses::all();
  }
  if (DL.getPointerSizeInBits(0) != kPtrBits ||
      DL.isNonIntegralAddressSpace(0)) {
    if (ObfVerbose)
      errs() << "[icall] " << F.getName()
             << ": encoded tables require integral 64-bit pointers\n";
    return PreservedAnalyses::all();
  }

  LoopInfo &LI = AM.getResult<LoopAnalysis>(F);
  llvm::obf::Rng SelectRng = Ctx.R.fork("icall.site.select");
  llvm::obf::Rng SiteRngRoot = Ctx.R.fork("icall.site.decode");
  SmallVector<CallBase *, 32> Sites;

  for (BasicBlock &BB : F) {
    if (!AllowLoops && LI.getLoopFor(&BB))
      continue;
    for (Instruction &I : BB) {
      auto *CB = dyn_cast<CallBase>(&I);
      if (!isEligibleCall(CB, AllowDSOLocal, IncludeExternal))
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
      errs() << "[icall] " << F.getName()
             << ": no eligible calls for the current local/external/loop "
                "policy\n";
    return PreservedAnalyses::all();
  }

  unsigned Level = effectiveLevel(Cfg.level);
  TableState TS =
      getOrCreateTable(M, F, ModuleScope, Level, Ctx.MasterSeed, Ctx.Ann);
  if (!TS.Table)
    return PreservedAnalyses::all();

  unsigned Converted = 0;
  unsigned SiteNo = 0;
  for (CallBase *CB : Sites) {
    Function *Callee = CB->getCalledFunction();
    if (!Callee || !TS.SlotOf.count(Callee))
      continue;
    llvm::obf::Rng SiteRng = SiteRngRoot.fork(++SiteNo);
    if (!lowerCallSite(*CB, *Callee, TS, SiteRng))
      continue;
    ++Converted;
    ++ICallConverted;
  }

  if (ObfVerbose)
    errs() << "[icall] " << F.getName() << ": table-indirected " << Converted
           << " call site(s); level=" << TS.Level
           << ", scope=" << (TS.ModuleScope ? "module" : "function")
           << ", runtimeMask=" << (TS.RuntimeMask ? "yes" : "no")
           << ", external=" << (IncludeExternal ? "include" : "skip")
           << ", loops=" << (AllowLoops ? "include" : "skip")
           << ", maxSites=" << Cfg.maxSites << "\n";

  return Converted ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
