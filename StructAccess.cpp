#include "llvm/Transforms/Obfuscator/StructAccess.h"

#include "llvm/ADT/Statistic.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

using namespace llvm;

#define DEBUG_TYPE "obf-struct-access"

STATISTIC(NumStructAccessRewrites, "Number of constant-offset GEPs rewritten as opaque byte offsets");

namespace {

static bool constantIndex(const GetElementPtrInst *GEP, unsigned Op, uint64_t &Out) {
  auto *CI = dyn_cast<ConstantInt>(GEP->getOperand(Op));
  if (!CI || CI->isNegative())
    return false;
  Out = CI->getZExtValue();
  return true;
}

static bool computeByteOffset(const GetElementPtrInst *GEP, const DataLayout &DL,
                              uint64_t &ByteOffset) {
  Type *SrcTy = GEP->getSourceElementType();
  if (!SrcTy || !SrcTy->isSized() || DL.getTypeAllocSize(SrcTy).isScalable())
    return false;

  // Clang -O2 lowers JNI vtable GEPs to `getelementptr i8, ptr %p, i64 48`.
  if (GEP->getNumIndices() == 1) {
    uint64_t Idx = 0;
    if (!constantIndex(GEP, 1, Idx) || Idx == 0)
      return false;
    TypeSize Sz = DL.getTypeAllocSize(SrcTy);
    if (Sz.isScalable())
      return false;
    ByteOffset = Idx * Sz.getFixedValue();
    return ByteOffset != 0;
  }

  if (GEP->getNumIndices() != 2)
    return false;

  uint64_t First = 0, Second = 0;
  if (!constantIndex(GEP, 1, First) || !constantIndex(GEP, 2, Second))
    return false;
  if (First != 0)
    return false;

  if (auto *ST = dyn_cast<StructType>(SrcTy)) {
    if (ST->isOpaque() || !ST->isSized() || Second >= ST->getNumElements())
      return false;
    ByteOffset = DL.getStructLayout(ST)->getElementOffset(
        static_cast<unsigned>(Second));
    return true;
  }

  if (auto *AT = dyn_cast<ArrayType>(SrcTy)) {
    TypeSize Sz = DL.getTypeAllocSize(AT->getElementType());
    if (Sz.isScalable())
      return false;
    ByteOffset = Second * Sz.getFixedValue();
    return ByteOffset != 0;
  }

  return false;
}

} // namespace

PreservedAnalyses StructAccessPass::run(Function &F,
                                         FunctionAnalysisManager &AM) {
  if (F.isDeclaration() || F.empty())
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx PassCtx(F, AM, "structaccess");
  auto PC = PassCtx.OC.getPassConfig("structaccess");
  if (!PC)
    return PreservedAnalyses::all();

  StructAccessConfig Cfg = StructAccessConfig::fromPassConfig(*PC);
  if (!Cfg.validate() || !Cfg.enable || Cfg.prob == 0)
    return PreservedAnalyses::all();

  auto &FOC = *AM.getResult<FunctionObfContextAnalysis>(F);
  if (F.hasFnAttribute(Attribute::Naked) ||
      F.hasFnAttribute(Attribute::ReturnsTwice) || FOC.HasCallBr ||
      FOC.HasMustTail) {
    llvm::obf::recordObfPassSkip(FOC, "structaccess",
                                 "unsupported_function_shape");
    return PreservedAnalyses::all();
  }

  const DataLayout &DL = F.getParent()->getDataLayout();
  auto SelectRng = PassCtx.R.fork("field-geps");
  SmallVector<GetElementPtrInst *, 32> Candidates;

  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      auto *GEP = dyn_cast<GetElementPtrInst>(&I);
      if (!GEP || GEP->getPointerAddressSpace() != 0)
        continue;
      uint64_t ByteOffset = 0;
      if (!computeByteOffset(GEP, DL, ByteOffset))
        continue;
      Candidates.push_back(GEP);
    }
  }

  unsigned Rewritten = 0;
  for (GetElementPtrInst *GEP : Candidates) {
    if (!GEP->getParent())
      continue;
    if (SelectRng.range(100) >= Cfg.prob)
      continue;

    uint64_t ByteOffset = 0;
    if (!computeByteOffset(GEP, DL, ByteOffset))
      continue;

    IntegerType *IndexTy = DL.getIndexType(F.getContext(), GEP->getPointerAddressSpace());
    if (!IndexTy)
      continue;
    unsigned IndexBits = IndexTy->getBitWidth();
    if (IndexBits < 64 && ByteOffset >= (uint64_t(1) << IndexBits))
      continue;

    IRBuilder<> B(GEP);
    // hideConstantInt already pins a non-constant byte offset. Rebuild the
    // address in the integer domain so AArch64 cannot sink a recovered
    // immediate into `ldr [base, #0x30]`.
    std::string OffTag = ("sa.off." + Twine(Rewritten)).str();
    Value *Offset = llvm::obf::hideConstantInt(B, SelectRng, IndexTy, ByteOffset,
                                               OffTag);
    Value *BaseInt = B.CreatePtrToInt(GEP->getPointerOperand(), IndexTy,
                                      GEP->getName() + ".base");
    Value *AddrInt = B.CreateAdd(BaseInt, Offset, GEP->getName() + ".addr");
    Value *Key = llvm::obf::deriveRuntimePtrKey(B, SelectRng, "sa.ptr");
    if (Key->getType() != IndexTy)
      Key = B.CreateZExtOrTrunc(Key, IndexTy, "sa.ptr.tr");
    AddrInt = B.CreateXor(AddrInt, Key, GEP->getName() + ".msk");
    AddrInt = B.CreateXor(AddrInt, Key, GEP->getName() + ".unmsk");
    Value *FieldPtr = B.CreateIntToPtr(AddrInt, GEP->getType(),
                                       GEP->getName() + ".field");
    if (auto *FI = dyn_cast<Instruction>(FieldPtr)) {
      FI->setDebugLoc(GEP->getDebugLoc());
      FI->copyMetadata(*GEP);
    }
    GEP->replaceAllUsesWith(FieldPtr);
    GEP->eraseFromParent();

    ++NumStructAccessRewrites;
    ++Rewritten;
    if (Cfg.maxSites != 0 && Rewritten >= Cfg.maxSites)
      break;
  }

  if (Rewritten == 0) {
    if (Candidates.empty())
      llvm::obf::recordObfPassSkip(FOC, "structaccess",
                                   "no_eligible_struct_fields");
    return PreservedAnalyses::all();
  }

  return PreservedAnalyses::none();
}
