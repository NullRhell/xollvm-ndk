#include "llvm/Transforms/Obfuscator/IndirectGlobal.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/EHUtils.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"

#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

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

enum : unsigned { kDecXor = 0, kDecRot = 1, kDecAffine = 2, kDecMulXor = 3 };

struct DecodeRecipe {
  unsigned Kind = kDecXor;
  uint64_t K0 = 0;
  uint64_t K1 = 0;
  uint64_t Inv = 0;
  unsigned Rot = 1;
};

struct IndGvTable {
  GlobalVariable *GV = nullptr;
  GlobalVariable *MaskGV = nullptr;
  unsigned Size = 0;
  unsigned Level = 1;
  bool RuntimeMasked = false;
  uint64_t TableKey = 0;
  uint64_t AffineMul = 1;
  uint64_t AffineAdd = 0;
  uint64_t AffineInv = 1;
  DenseMap<GlobalVariable *, unsigned> SlotOf;
};

static uint64_t modInverseOdd64(uint64_t A) {
  uint64_t Inv = 1;
  for (int I = 0; I < 6; ++I)
    Inv *= 2 - A * Inv;
  return Inv;
}

static DecodeRecipe makeRecipe(llvm::obf::Rng &Rng, unsigned Level) {
  DecodeRecipe R;
  unsigned Families = Level >= 3 ? 4u : (Level >= 2 ? 3u : 2u);
  R.Kind = Rng.range(Families);
  R.K0 = Rng.u64();
  R.K1 = Rng.u64() | 1ull;
  R.Rot = 1u + Rng.range(63);
  if (R.Kind == kDecAffine)
    R.Inv = modInverseOdd64(R.K0 | 1ull);
  else if (R.Kind == kDecMulXor)
    R.Inv = modInverseOdd64(R.K1 | 1ull);
  if (!R.K0)
    R.K0 = Rng.u64() | 1ull;
  return R;
}

static Value *rotl64(IRBuilder<> &B, Value *X, unsigned R) {
  R &= 63u;
  if (!R)
    return X;
  Type *I64 = X->getType();
  return B.CreateOr(B.CreateShl(X, ConstantInt::get(I64, R), "indgv.rot.l"),
                    B.CreateLShr(X, ConstantInt::get(I64, 64u - R), "indgv.rot.r"),
                    "indgv.rot");
}

static Value *rotr64(IRBuilder<> &B, Value *X, unsigned R) {
  return rotl64(B, X, (64u - (R & 63u)) & 63u);
}

static Value *decodeWord(IRBuilder<> &B, Value *X, const DecodeRecipe &R,
                         StringRef Tag) {
  Type *I64 = X->getType();
  switch (R.Kind) {
  case kDecRot: {
    Value *Y = B.CreateXor(X, ConstantInt::get(I64, R.K0), (Tag + ".rx").str());
    return rotr64(B, Y, R.Rot);
  }
  case kDecAffine: {
    Value *Y = B.CreateSub(X, ConstantInt::get(I64, R.K1), (Tag + ".as").str());
    return B.CreateMul(Y, ConstantInt::get(I64, R.Inv), (Tag + ".am").str());
  }
  case kDecMulXor: {
    Value *Y = B.CreateMul(X, ConstantInt::get(I64, R.Inv), (Tag + ".mm").str());
    return B.CreateXor(Y, ConstantInt::get(I64, R.K0), (Tag + ".mx").str());
  }
  default:
    return B.CreateXor(X, ConstantInt::get(I64, R.K0), (Tag + ".xx").str());
  }
}

static Value *mbaMixIndex(IRBuilder<> &B, Value *Idx, unsigned Level,
                          llvm::obf::Rng &Rng, StringRef Tag) {
  Type *I32 = Idx->getType();
  uint32_t A = Rng.u32() | 1u;
  uint32_t Add = Rng.u32();
  uint32_t Inv = 1;
  for (int I = 0; I < 5; ++I)
    Inv *= 2u - A * Inv;
  Value *T = B.CreateAdd(B.CreateMul(Idx, ConstantInt::get(I32, A),
                                    (Tag + ".imul").str()),
                         ConstantInt::get(I32, Add), (Tag + ".iadd").str());
  Value *Back = B.CreateMul(B.CreateSub(T, ConstantInt::get(I32, Add),
                                       (Tag + ".isub").str()),
                            ConstantInt::get(I32, Inv), (Tag + ".iinv").str());
  if (Level >= 2) {
    Value *K = ConstantInt::get(I32, Rng.u32());
    Back = B.CreateXor(B.CreateXor(Back, K, (Tag + ".ix1").str()), K,
                       (Tag + ".ix2").str());
  }
  if (Level >= 3) {
    Value *Not = B.CreateNot(Back, (Tag + ".inot").str());
    Back = B.CreateNot(Not, (Tag + ".inot2").str());
    uint32_t R = 1u + Rng.range(31);
    Value *Rot = B.CreateOr(
        B.CreateShl(Back, ConstantInt::get(I32, R)),
        B.CreateLShr(Back, ConstantInt::get(I32, 32u - R)), (Tag + ".irot").str());
    Back = B.CreateOr(
        B.CreateLShr(Rot, ConstantInt::get(I32, R)),
        B.CreateShl(Rot, ConstantInt::get(I32, 32u - R)), (Tag + ".iror").str());
  }
  return Back;
}

static GlobalVariable *makeDecoyGlobal(Module &M, llvm::obf::Rng &Rng,
                                       StringRef Prefix) {
  LLVMContext &C = M.getContext();
  Type *I64 = Type::getInt64Ty(C);
  auto *GV = new GlobalVariable(
      M, I64, /*isConstant=*/false, GlobalValue::PrivateLinkage,
      ConstantInt::get(I64, Rng.u64()),
      (Prefix + ".d." + std::to_string(Rng.u32())).str());
  GV->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
  GV->setAlignment(Align(8));
  return GV;
}

static void writeSlotMetadata(Module &M, GlobalVariable *Table,
                              const DenseMap<GlobalVariable *, unsigned> &SlotOf) {
  LLVMContext &C = M.getContext();
  NamedMDNode *N = M.getOrInsertNamedMetadata("obf.indgv.slots");
  SmallVector<std::pair<GlobalVariable *, unsigned>, 16> Ordered;
  Ordered.reserve(SlotOf.size());
  for (const auto &KV : SlotOf)
    Ordered.push_back({KV.first, KV.second});
  llvm::sort(Ordered, [](const auto &A, const auto &B) {
    if (A.second != B.second)
      return A.second < B.second;
    return A.first->getName() < B.first->getName();
  });
  for (const auto &KV : Ordered) {
    Metadata *Ops[] = {ValueAsMetadata::get(Table), ValueAsMetadata::get(KV.first),
                       ConstantAsMetadata::get(
                           ConstantInt::get(Type::getInt32Ty(C), KV.second))};
    N->addOperand(MDNode::get(C, Ops));
  }
}

static bool readSlotMetadata(Module &M, GlobalVariable *Table,
                             DenseMap<GlobalVariable *, unsigned> &SlotOf) {
  NamedMDNode *N = M.getNamedMetadata("obf.indgv.slots");
  if (!N)
    return false;
  bool Any = false;
  for (MDNode *Node : N->operands()) {
    if (!Node || Node->getNumOperands() < 3)
      continue;
    auto *TabMD = dyn_cast<ValueAsMetadata>(Node->getOperand(0));
    auto *GVMD = dyn_cast<ValueAsMetadata>(Node->getOperand(1));
    auto *SlotMD = dyn_cast<ConstantAsMetadata>(Node->getOperand(2));
    if (!TabMD || !GVMD || !SlotMD)
      continue;
    if (TabMD->getValue() != Table)
      continue;
    auto *GV = dyn_cast<GlobalVariable>(GVMD->getValue());
    auto *CI = dyn_cast<ConstantInt>(SlotMD->getValue());
    if (!GV || !CI)
      continue;
    SlotOf[GV] = static_cast<unsigned>(CI->getZExtValue());
    Any = true;
  }
  return Any;
}

static IndGvTable buildPointerTable(Module &M, ArrayRef<GlobalVariable *> Reals,
                                    llvm::obf::Rng &Rng, unsigned Level,
                                    StringRef TableName, bool RuntimeMasked) {
  IndGvTable Out;
  Out.Level = Level ? Level : 2;
  Out.RuntimeMasked = RuntimeMasked;
  LLVMContext &C = M.getContext();
  Type *I64 = Type::getInt64Ty(C);
  Type *PtrTy = PointerType::getUnqual(C);

  SmallVector<GlobalVariable *, 32> Entries(Reals.begin(), Reals.end());
  unsigned Decoys = Out.Level >= 3 ? 6u : (Out.Level >= 2 ? 4u : 2u);
  for (unsigned I = 0; I < Decoys; ++I)
    Entries.push_back(makeDecoyGlobal(M, Rng, TableName));
  Rng.shuffle(MutableArrayRef<GlobalVariable *>(Entries.data(), Entries.size()));
  Out.Size = static_cast<unsigned>(Entries.size());
  for (unsigned I = 0; I < Entries.size(); ++I)
    if (isEligibleGlobal(Entries[I]))
      Out.SlotOf[Entries[I]] = I;

  Out.TableKey = Rng.u64();
  if (!Out.TableKey)
    Out.TableKey = 0xD1B54A32D192ED03ull;
  Out.AffineMul = Rng.u64() | 1ull;
  Out.AffineAdd = Rng.u64();
  Out.AffineInv = modInverseOdd64(Out.AffineMul);

  auto PersistRecipe = [&]() {
    ArrayType *RTy = ArrayType::get(I64, 5);
    Constant *Vals[] = {
        ConstantInt::get(I64, Out.Level),
        ConstantInt::get(I64, Out.TableKey),
        ConstantInt::get(I64, Out.AffineMul),
        ConstantInt::get(I64, Out.AffineAdd),
        ConstantInt::get(I64, Out.AffineInv)};
    auto *RGV = new GlobalVariable(
        M, RTy, /*isConstant=*/true, GlobalValue::PrivateLinkage,
        ConstantArray::get(RTy, Vals), (TableName + ".recipe").str());
    RGV->setAlignment(Align(8));
  };

  if (!RuntimeMasked) {
    SmallVector<Constant *, 32> Ptrs;
    Ptrs.reserve(Entries.size());
    for (GlobalVariable *GV : Entries)
      Ptrs.push_back(GV);
    ArrayType *Ty = ArrayType::get(PtrTy, Entries.size());
    Out.GV = new GlobalVariable(M, Ty, /*isConstant=*/true,
                                GlobalValue::PrivateLinkage,
                                ConstantArray::get(Ty, Ptrs), TableName);
    Out.GV->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
    Out.GV->setAlignment(Align(8));
  } else {
    ArrayType *Ty = ArrayType::get(I64, Entries.size());
    Out.GV = new GlobalVariable(M, Ty, /*isConstant=*/false,
                                GlobalValue::PrivateLinkage,
                                ConstantAggregateZero::get(Ty), TableName);
    Out.GV->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
    Out.GV->setAlignment(Align(8));

    Out.MaskGV = new GlobalVariable(
        M, I64, /*isConstant=*/false, GlobalValue::PrivateLinkage,
        ConstantInt::get(I64, 0), (TableName + ".mask").str());
    Out.MaskGV->setAlignment(Align(8));

    std::string CtorName = (TableName + ".init").str();
    Function *CtorFn = M.getFunction(CtorName);
    if (!CtorFn) {
      FunctionType *CtorTy =
          FunctionType::get(Type::getVoidTy(C), /*isVarArg=*/false);
      CtorFn = Function::Create(CtorTy, GlobalValue::PrivateLinkage, CtorName, M);
      llvm::obf::markObfNoInline(*CtorFn);
      CtorFn->addFnAttr(Attribute::NoUnwind);
      llvm::obf::markObfGenerated(*CtorFn);
      BasicBlock *Entry = BasicBlock::Create(C, "entry", CtorFn);
      IRBuilder<> B(Entry);
      DecodeRecipe TableRecipe;
      TableRecipe.Kind = Out.Level >= 3 ? kDecAffine : kDecXor;
      TableRecipe.K0 = Out.AffineMul;
      TableRecipe.K1 = Out.AffineAdd;
      TableRecipe.Inv = Out.AffineInv;
      // Stage raw pointers in a private table so the constructor loads them
      // instead of emitting a direct ADRP/ADD to each target. Cross-section
      // ptrtoint differences are not legal with -ffunction-sections.
      ArrayType *RawTy = ArrayType::get(PtrTy, Entries.size());
      SmallVector<Constant *, 32> RawInit;
      for (GlobalVariable *GV : Entries)
        RawInit.push_back(GV);
      auto *RawGV = new GlobalVariable(
          M, RawTy, /*isConstant=*/true, GlobalValue::PrivateLinkage,
          ConstantArray::get(RawTy, RawInit), (TableName + ".raw").str());
      RawGV->setAlignment(Align(8));

      Value *RtKey = llvm::obf::deriveRuntimePtrKey(B, Rng, "indgv.ctor");
      for (unsigned I = 0; I < Entries.size(); ++I) {
        Value *RawPtr = B.CreateConstInBoundsGEP2_64(RawTy, RawGV, 0, I);
        LoadInst *RawLd = B.CreateLoad(PtrTy, RawPtr, "indgv.init.raw");
        RawLd->setVolatile(true);
        Value *Pi = B.CreatePtrToInt(RawLd, I64, "indgv.init.p2i");
        Value *Enc = Pi;
        if (TableRecipe.Kind == kDecAffine) {
          Enc = B.CreateAdd(
              B.CreateMul(Pi, ConstantInt::get(I64, Out.AffineMul)),
              ConstantInt::get(I64, Out.AffineAdd), "indgv.init.aff");
        } else {
          Enc = B.CreateXor(Pi, ConstantInt::get(I64, Out.TableKey),
                            "indgv.init.xor");
        }
        Enc = B.CreateXor(Enc, RtKey, "indgv.init.mask");
        Value *Slot = B.CreateConstInBoundsGEP2_64(Ty, Out.GV, 0, I);
        B.CreateStore(Enc, Slot)->setVolatile(true);
      }
      B.CreateStore(RtKey, Out.MaskGV)->setVolatile(true);
      B.CreateRetVoid();
      appendToGlobalCtors(M, CtorFn, /*Priority=*/0, nullptr);
    }
    PersistRecipe();
  }

  writeSlotMetadata(M, Out.GV, Out.SlotOf);
  return Out;
}

static bool loadExistingRuntimeTable(Module &M, StringRef TableName,
                                     IndGvTable &Out) {
  GlobalVariable *GV = M.getGlobalVariable(TableName, /*AllowInternal=*/true);
  if (!GV)
    return false;
  Out.GV = GV;
  Out.MaskGV = M.getGlobalVariable((TableName + ".mask").str(), true);
  Out.RuntimeMasked = Out.MaskGV != nullptr;
  if (auto *AT = dyn_cast<ArrayType>(GV->getValueType()))
    Out.Size = static_cast<unsigned>(AT->getNumElements());
  if (GlobalVariable *RGV =
          M.getGlobalVariable((TableName + ".recipe").str(), true)) {
    if (auto *CA = dyn_cast<ConstantArray>(RGV->getInitializer())) {
      auto Imm = [&](unsigned I) -> uint64_t {
        if (I >= CA->getNumOperands())
          return 0;
        if (auto *CI = dyn_cast<ConstantInt>(CA->getOperand(I)))
          return CI->getZExtValue();
        return 0;
      };
      Out.Level = static_cast<unsigned>(Imm(0));
      Out.TableKey = Imm(1);
      Out.AffineMul = Imm(2);
      Out.AffineAdd = Imm(3);
      Out.AffineInv = Imm(4);
    }
  }
  return readSlotMetadata(M, GV, Out.SlotOf);
}

static Value *resolveGlobal(IRBuilder<> &B, IndGvTable &Tab, unsigned Slot,
                            const DecodeRecipe &Site, llvm::obf::Rng &Rng,
                            StringRef Tag) {
  LLVMContext &C = B.getContext();
  Type *I32 = Type::getInt32Ty(C);
  Type *I64 = Type::getInt64Ty(C);
  Type *PtrTy = PointerType::getUnqual(C);

  Value *Idx = ConstantInt::get(I32, Slot);
  Idx = mbaMixIndex(B, Idx, Tab.Level, Rng, Tag);
  // Keep the mixed index live across a volatile load so IRBuilder/constant
  // folding cannot collapse the MBA back to the raw slot number.
  if (Tab.MaskGV) {
    // Two INDEPENDENT volatile loads, not one load truncated twice: XOR-ing
    // a value against itself (Z ^ Z2 where both come from the same SSA
    // value) is a constant 0 that InstCombine folds away regardless of the
    // load's volatility -- `volatile` only stops the load itself from being
    // elided/reordered/duplicated, it does nothing to stop the optimizer
    // from simplifying an expression that uses one resulting value twice.
    // Two distinct volatile loads are what actually keeps this live, same
    // as the equivalent idiom in VirtualCall.cpp's makeRuntimeZeroDelta.
    LoadInst *L1 = B.CreateLoad(Type::getInt64Ty(B.getContext()), Tab.MaskGV,
                                (Tag + ".idxmix1").str());
    L1->setVolatile(true);
    LoadInst *L2 = B.CreateLoad(Type::getInt64Ty(B.getContext()), Tab.MaskGV,
                                (Tag + ".idxmix2").str());
    L2->setVolatile(true);
    Value *Z = B.CreateTrunc(L1, I32, (Tag + ".idxz").str());
    Value *Z2 = B.CreateTrunc(L2, I32, (Tag + ".idxz2").str());
    Idx = B.CreateAdd(Idx, B.CreateXor(Z, Z2, (Tag + ".idxdelta").str()),
                      (Tag + ".idxlive").str());
  }

  Value *GEPIdx[] = {ConstantInt::get(I32, 0), Idx};
  Value *SlotPtr =
      B.CreateInBoundsGEP(Tab.GV->getValueType(), Tab.GV, GEPIdx,
                          (Tag + ".slot").str());

  Value *Addr64 = nullptr;
  if (!Tab.RuntimeMasked) {
    LoadInst *Loaded = B.CreateLoad(PtrTy, SlotPtr, (Tag + ".ld").str());
    Loaded->setVolatile(true);
    Loaded->setAlignment(Align(8));
    Addr64 = B.CreatePtrToInt(Loaded, I64, (Tag + ".p2i").str());
    // Per-site launder: encode then decode so the loaded pointer is not a
    // naked inttoptr of the table entry.
    Value *Laundered = Addr64;
    switch (Site.Kind) {
    case kDecRot:
      // decodeWord(rot) = rotr(x ^ K0); inverse is rotl(x) ^ K0.
      Laundered = B.CreateXor(rotl64(B, Addr64, Site.Rot),
                              ConstantInt::get(I64, Site.K0));
      break;
    case kDecAffine:
      Laundered = B.CreateAdd(
          B.CreateMul(Addr64, ConstantInt::get(I64, Site.K0 | 1ull)),
          ConstantInt::get(I64, Site.K1));
      break;
    case kDecMulXor:
      Laundered = B.CreateMul(
          B.CreateXor(Addr64, ConstantInt::get(I64, Site.K0)),
          ConstantInt::get(I64, Site.K1 | 1ull));
      break;
    default:
      Laundered = B.CreateXor(Addr64, ConstantInt::get(I64, Site.K0));
      break;
    }
    Addr64 = decodeWord(B, Laundered, Site, Tag);
  } else {
    LoadInst *Loaded = B.CreateLoad(I64, SlotPtr, (Tag + ".ld").str());
    Loaded->setVolatile(true);
    Loaded->setAlignment(Align(8));
    LoadInst *MaskL = B.CreateLoad(I64, Tab.MaskGV, (Tag + ".mask").str());
    MaskL->setVolatile(true);
    MaskL->setAlignment(Align(8));
    Value *Unmasked =
        B.CreateXor(Loaded, MaskL, (Tag + ".unmask").str());
    if (Tab.Level >= 3) {
      Value *T = B.CreateSub(Unmasked, ConstantInt::get(I64, Tab.AffineAdd),
                             (Tag + ".as").str());
      Addr64 = B.CreateMul(T, ConstantInt::get(I64, Tab.AffineInv),
                           (Tag + ".am").str());
    } else {
      Addr64 = B.CreateXor(Unmasked, ConstantInt::get(I64, Tab.TableKey),
                           (Tag + ".tk").str());
    }
    // Second per-site non-linear stage. Encode must be the exact inverse of
    // decodeWord for the selected family.
    Value *Stage = Addr64;
    switch (Site.Kind) {
    case kDecRot:
      Stage = B.CreateXor(rotl64(B, Addr64, Site.Rot),
                          ConstantInt::get(I64, Site.K0));
      break;
    case kDecAffine:
      Stage = B.CreateAdd(
          B.CreateMul(Addr64, ConstantInt::get(I64, Site.K0 | 1ull)),
          ConstantInt::get(I64, Site.K1));
      break;
    case kDecMulXor:
      Stage = B.CreateMul(B.CreateXor(Addr64, ConstantInt::get(I64, Site.K0)),
                          ConstantInt::get(I64, Site.K1 | 1ull));
      break;
    default:
      Stage = B.CreateXor(Addr64, ConstantInt::get(I64, Site.K0));
      break;
    }
    Addr64 = decodeWord(B, Stage, Site, Tag);
    if (Tab.Level >= 3) {
      DecodeRecipe Extra = Site;
      Extra.Kind = kDecRot;
      Extra.Rot = Site.Rot ? Site.Rot : 7;
      Value *R = rotl64(B, Addr64, Extra.Rot);
      Addr64 = rotr64(B, R, Extra.Rot);
    }
  }
  return B.CreateIntToPtr(Addr64, PtrTy, (Tag + ".resolved").str());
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
  if (F.isDeclaration() ||
      (llvm::obf::isObfGenerated(F) && !llvm::obf::isObfExtracted(F)) ||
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

  if (PC->params.count("mode") || PC->params.count("cache"))
    errs() << "[indgv] warning: 'mode'/'cache' are deprecated no-ops; "
              "indgv uses a shuffled pointer table\n";

  const DataLayout &DL = F.getParent()->getDataLayout();
  if (DL.getPointerSizeInBits(0) != 64 || DL.isNonIntegralAddressSpace(0)) {
    if (ObfVerbose)
      errs() << "[indgv] " << F.getName()
             << ": table decoding requires integral 64-bit pointers\n";
    return PreservedAnalyses::all();
  }

  const unsigned Level = Cfg.level ? Cfg.level : 2u;
  const bool RuntimeMasked = Level >= 2;

  // Collect globals referenced by this function before creating our table.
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
  llvm::obf::Rng SiteRng = Ctx.R.fork("indgv.site");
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

  Module &M = *F.getParent();
  IndGvTable Tab;
  if (Cfg.moduleScope) {
    const std::string TableName = ".obf.indgv.mod";
    if (!loadExistingRuntimeTable(M, TableName, Tab) || !Tab.GV) {
      SmallVector<GlobalVariable *, 32> ModuleGlobals;
      for (GlobalVariable &GV : M.globals())
        if (isEligibleGlobal(&GV))
          ModuleGlobals.push_back(&GV);
      llvm::obf::Rng TableRng(llvm::obf::deriveSeed(Ctx.MasterSeed, "indgv.mod"));
      Tab = buildPointerTable(M, ModuleGlobals, TableRng, Level, TableName,
                              RuntimeMasked);
    }
  } else {
    std::string TableName = ".obf.indgv." + symSuffix(F);
    llvm::obf::Rng TableRng = Ctx.R.fork("indgv.table");
    Tab = buildPointerTable(M, Chosen, TableRng, Level, TableName, RuntimeMasked);
  }
  if (!Tab.GV)
    return PreservedAnalyses::all();

  unsigned ConvertedGlobals = 0;
  unsigned RewrittenUses = 0;
  unsigned SiteIdx = 0;

  auto ResolveAt = [&](IRBuilder<> &B, GlobalVariable *GV,
                       StringRef Tag) -> Value * {
    auto It = Tab.SlotOf.find(GV);
    if (It == Tab.SlotOf.end())
      return nullptr;
    DecodeRecipe Site = makeRecipe(SiteRng, Level);
    ++SiteIdx;
    return resolveGlobal(B, Tab, It->second, Site, SiteRng, Tag);
  };

  for (GlobalVariable *GV : Chosen) {
    SmallVector<Use *, 16> Uses;
    collectInstructionUses(GV, F, Uses);
    if (Uses.empty())
      continue;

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
          Resolved = ResolveAt(B, GV, "indgv.phi");
          if (!Resolved)
            continue;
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

      IRBuilder<> B(I);
      Value *Resolved = ResolveAt(B, GV, "indgv");
      if (!Resolved)
        continue;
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

  (void)SiteIdx;
  if (!ConvertedGlobals)
    return PreservedAnalyses::all();

  if (ObfVerbose)
    errs() << "[indgv] " << F.getName() << ": indirect "
           << ConvertedGlobals << " global(s), " << RewrittenUses
           << " use(s), shuffled table + per-site decode, level=" << Level
           << (Cfg.moduleScope ? ", scope=module" : ", scope=function")
           << "; EH/aliases and unsupported constant users remain direct\n";

  return PreservedAnalyses::none();
}
