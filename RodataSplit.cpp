#include "llvm/Transforms/Obfuscator/RodataSplit.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/ObfuscationAnnotationAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"

using namespace llvm;

#define DEBUG_TYPE "rodatasplit"

STATISTIC(RodataSplitTables, "Constant arrays sliced by rodatasplit");

namespace {

struct RodataCfg {
  bool enable = false;
  unsigned chunks = 4;
  int prob = 100;
};

static RodataCfg moduleConfig(Module &M, ModuleAnalysisManager &MAM) {
  RodataCfg Acc;
  auto &Ann = MAM.getResult<ObfuscationAnnotationAnalysis>(M);
  for (auto &It : Ann.PerFunction) {
    auto PC = It.second.getPassConfig("rodatasplit");
    if (!PC)
      continue;
    RodataSplitConfig Local = RodataSplitConfig::fromPassConfig(*PC);
    if (!Local.validate() || !Local.enable)
      continue;
    Acc.enable = true;
    Acc.chunks = std::max(Acc.chunks, Local.chunks);
    Acc.prob = std::max(Acc.prob, Local.prob);
  }
  return Acc;
}

static bool skipGlobal(const GlobalVariable &GV) {
  if (!GV.hasInitializer() || !GV.isConstant())
    return true;
  if (GV.hasSection())
    return true;
  if (!GV.isDiscardableIfUnused() || !GV.hasLocalLinkage())
    return true;
  if (GV.getMetadata("obf.owned.se") || GV.getMetadata("obf.owned.rds") ||
      GV.getMetadata("obf.watermark"))
    return true;
  StringRef N = GV.getName();
  if (N.starts_with(".obf.") || N.starts_with("llvm.") ||
      N == "__archaic_watermark" || N.starts_with(".strenc") ||
      N.starts_with("strenc."))
    return true;
  return false;
}

static bool serializeArray(Constant *Init, SmallVectorImpl<uint8_t> &Bytes,
                           unsigned &ElemBits) {
  Bytes.clear();
  if (auto *CDA = dyn_cast<ConstantDataSequential>(Init)) {
    // Skip C strings; strenc owns those. Raw i8 tables remain eligible.
    if (CDA->isCString())
      return false;
    Type *Elt = CDA->getElementType();
    if (!Elt->isIntegerTy())
      return false;
    ElemBits = Elt->getIntegerBitWidth();
    if (ElemBits != 8 && ElemBits != 16 && ElemBits != 32 && ElemBits != 64)
      return false;
    unsigned N = CDA->getNumElements();
    for (unsigned I = 0; I < N; ++I) {
      uint64_t V = CDA->getElementAsInteger(I);
      for (unsigned B = 0; B < ElemBits / 8; ++B)
        Bytes.push_back((uint8_t)((V >> (8 * B)) & 0xFF));
    }
    return Bytes.size() >= 8;
  }
  auto *CA = dyn_cast<ConstantArray>(Init);
  if (!CA)
    return false;
  auto *AT = dyn_cast<ArrayType>(CA->getType());
  if (!AT || !AT->getElementType()->isIntegerTy())
    return false;
  ElemBits = AT->getElementType()->getIntegerBitWidth();
  if (ElemBits != 8 && ElemBits != 16 && ElemBits != 32 && ElemBits != 64)
    return false;
  for (unsigned I = 0, N = CA->getNumOperands(); I < N; ++I) {
    auto *CI = dyn_cast<ConstantInt>(CA->getOperand(I));
    if (!CI)
      return false;
    uint64_t V = CI->getZExtValue();
    for (unsigned B = 0; B < ElemBits / 8; ++B)
      Bytes.push_back((uint8_t)((V >> (8 * B)) & 0xFF));
  }
  return Bytes.size() >= 8;
}

static bool hasNonInstructionUsers(GlobalVariable *GV) {
  for (User *U : GV->users())
    if (!isa<Instruction>(U))
      return true;
  return false;
}

static bool pointerEscapes(GlobalVariable *GV) {
  for (User *U : GV->users()) {
    if (isa<ConstantExpr>(U) || isa<GlobalValue>(U))
      return true;
    auto *I = dyn_cast<Instruction>(U);
    if (!I)
      return true;
    if (isa<ReturnInst>(I))
      return true;
    if (auto *SI = dyn_cast<StoreInst>(I)) {
      if (SI->getValueOperand() == GV)
        return true;
    }
    if (auto *CB = dyn_cast<CallBase>(I)) {
      if (CB->getCalledOperand() == GV)
        return true;
      // GV passed as a plain call argument (the overwhelmingly common way a
      // data array reaches another function) must count as escaping too: if
      // the non-escaping path below is taken instead, the global's plaintext
      // gets reconstructed into a per-function entry-block alloca and
      // in-function uses are rewritten to that alloca's address. If the
      // callee here retains that address (stores it, caches it, returns it
      // transitively) beyond this call, it now points at F's stack frame,
      // which is gone once F returns -- a stack-use-after-return for
      // whoever later dereferences it.
      for (const Use &ArgU : CB->args())
        if (ArgU.get() == GV)
          return true;
    }
  }
  return false;
}

static GlobalVariable *makeByteGlobal(Module &M, ArrayRef<uint8_t> Data,
                                      StringRef Name) {
  ArrayType *Ty = ArrayType::get(Type::getInt8Ty(M.getContext()), Data.size());
  SmallVector<Constant *, 32> Elts;
  for (uint8_t B : Data)
    Elts.push_back(ConstantInt::get(Type::getInt8Ty(M.getContext()), B));
  auto *GV = new GlobalVariable(M, Ty, true, GlobalValue::PrivateLinkage,
                                ConstantArray::get(Ty, Elts), Name);
  GV->setMetadata("obf.owned.rds", MDNode::get(M.getContext(), {}));
  GV->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
  return GV;
}

static void reconstructInto(IRBuilder<> &B, Value *Dst, ArrayType *ArrTy,
                            ArrayRef<GlobalVariable *> Chunks,
                            ArrayRef<uint8_t> Keys, ArrayRef<unsigned> Sizes,
                            unsigned ElemBits) {
  Type *I8 = B.getInt8Ty();
  Type *I64 = B.getInt64Ty();
  Value *DstI8 = Dst;
  (void)ArrTy;
  unsigned Offset = 0;
  for (unsigned C = 0; C < Chunks.size(); ++C) {
    for (unsigned I = 0; I < Sizes[C]; ++I) {
      Value *SrcPtr = B.CreateInBoundsGEP(
          Chunks[C]->getValueType(), Chunks[C],
          {ConstantInt::get(I64, 0), ConstantInt::get(I64, I)}, "rds.src");
      LoadInst *Enc = B.CreateLoad(I8, SrcPtr, "rds.enc");
      // Volatile: Clang -O2 can otherwise constant-fold the XOR reconstruction
      // and materialize the original plaintext table back into .rodata.
      Enc->setVolatile(true);
      Value *Plain =
          B.CreateXor(Enc, ConstantInt::get(I8, Keys[C]), "rds.plain");
      Value *DstPtr = B.CreateInBoundsGEP(
          I8, DstI8, ConstantInt::get(I64, Offset + I), "rds.dst");
      StoreInst *St = B.CreateStore(Plain, DstPtr);
      St->setVolatile(true);
    }
    Offset += Sizes[C];
  }
  (void)ElemBits;
}

} // namespace

PreservedAnalyses RodataSplitPass::run(Module &M, ModuleAnalysisManager &MAM) {
  RodataCfg Cfg = moduleConfig(M, MAM);
  if (!Cfg.enable)
    return PreservedAnalyses::all();

  llvm::obf::ModPassCtx Ctx(M, MAM, "rodatasplit");
  llvm::obf::Rng SelectRng = Ctx.R.fork("select");
  llvm::obf::Rng KeyRng = Ctx.R.fork("keys");

  SmallVector<GlobalVariable *, 16> Work;
  for (GlobalVariable &GV : M.globals())
    if (!skipGlobal(GV))
      Work.push_back(&GV);

  bool Changed = false;
  for (GlobalVariable *GV : Work) {
    SmallVector<uint8_t, 64> Bytes;
    unsigned ElemBits = 0;
    if (!serializeArray(GV->getInitializer(), Bytes, ElemBits))
      continue;
    if (hasNonInstructionUsers(GV))
      continue;
    if (SelectRng.range(100) >= (unsigned)Cfg.prob)
      continue;

    unsigned ChunksN = Cfg.chunks;
    if (ChunksN > Bytes.size())
      ChunksN = (unsigned)Bytes.size();
    if (ChunksN < 2)
      continue;

    SmallVector<uint8_t, 8> Keys;
    SmallVector<unsigned, 8> Sizes;
    SmallVector<GlobalVariable *, 8> ChunkGVs;
    unsigned Base = (unsigned)Bytes.size() / ChunksN;
    unsigned Rem = (unsigned)Bytes.size() % ChunksN;
    unsigned Cursor = 0;
    for (unsigned C = 0; C < ChunksN; ++C) {
      unsigned Sz = Base + (C < Rem ? 1u : 0u);
      uint8_t Key = (uint8_t)(KeyRng.u32() & 0xFF);
      // The fallback for a zero key can itself wrap back to 0 (e.g. C=0xA6),
      // which would store that chunk as plaintext. Keep bumping until
      // non-zero, using a counter of its own so the chunk loop's own index
      // C is never mutated.
      for (unsigned Bump = 1; Key == 0; ++Bump)
        Key = (uint8_t)(0x5A + C + Bump);
      SmallVector<uint8_t, 32> Enc;
      for (unsigned I = 0; I < Sz; ++I)
        Enc.push_back(Bytes[Cursor + I] ^ Key);
      ChunkGVs.push_back(makeByteGlobal(M, Enc, ".obf.rds.chunk"));
      Keys.push_back(Key);
      Sizes.push_back(Sz);
      Cursor += Sz;
    }

    ArrayType *ArrTy = cast<ArrayType>(GV->getValueType());
    bool Escapes = pointerEscapes(GV);

    if (Escapes) {
      auto *Mut = new GlobalVariable(
          M, ArrTy, false, GlobalValue::PrivateLinkage,
          ConstantAggregateZero::get(ArrTy), ".obf.rds.buf");
      Mut->setMetadata("obf.owned.rds", MDNode::get(M.getContext(), {}));
      Mut->setAlignment(GV->getAlign().valueOrOne());

      FunctionType *CtorTy =
          FunctionType::get(Type::getVoidTy(M.getContext()), false);
      Function *Ctor = Function::Create(CtorTy, GlobalValue::InternalLinkage,
                                        ".obf.rds.ctor", M);
      llvm::obf::markObfGenerated(*Ctor);
      BasicBlock *BB = BasicBlock::Create(M.getContext(), "entry", Ctor);
      IRBuilder<> B(BB);
      reconstructInto(B, Mut, ArrTy, ChunkGVs, Keys, Sizes, ElemBits);
      B.CreateRetVoid();
      appendToGlobalCtors(M, Ctor, 0);
      GV->replaceAllUsesWith(Mut);
    } else {
      SmallPtrSet<Function *, 8> Seen;
      SmallVector<Function *, 8> Users;
      for (User *U : GV->users()) {
        auto *I = dyn_cast<Instruction>(U);
        if (!I)
          continue;
        Function *F = I->getFunction();
        if (F && Seen.insert(F).second)
          Users.push_back(F);
      }
      for (Function *F : Users) {
        if (!F || F->isDeclaration() || F->empty())
          continue;
        Instruction *IP = &*F->getEntryBlock().getFirstInsertionPt();
        IRBuilder<> B(IP);
        AllocaInst *Buf = B.CreateAlloca(ArrTy, nullptr, "rds.buf");
        Buf->setAlignment(GV->getAlign().valueOrOne());
        (void)ElemBits;
        reconstructInto(B, Buf, ArrTy, ChunkGVs, Keys, Sizes, ElemBits);
        for (User *U : make_early_inc_range(GV->users())) {
          auto *I = dyn_cast<Instruction>(U);
          if (!I || I->getFunction() != F)
            continue;
          I->replaceUsesOfWith(GV, Buf);
        }
      }
    }

    if (GV->use_empty())
      GV->eraseFromParent();
    ++RodataSplitTables;
    Changed = true;
  }

  if (ObfVerbose && Changed)
    errs() << "[rodatasplit] sliced " << (uint64_t)RodataSplitTables
           << " arrays\n";

  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
