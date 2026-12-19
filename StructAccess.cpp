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

STATISTIC(NumStructAccessRewrites, "Number of struct field GEPs rewritten as byte offsets");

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
      if (!GEP || !GEP->isInBounds() || GEP->getPointerAddressSpace() != 0 ||
          GEP->getNumIndices() != 2)
        continue;

      auto *ST = dyn_cast<StructType>(GEP->getSourceElementType());
      if (!ST || ST->isOpaque() || !ST->isSized() ||
          DL.getTypeAllocSize(ST).isScalable() || ST->getNumElements() == 0)
        continue;

      auto *ZeroIndex = dyn_cast<ConstantInt>(GEP->getOperand(1));
      auto *FieldIndex = dyn_cast<ConstantInt>(GEP->getOperand(2));
      if (!ZeroIndex || !ZeroIndex->isZero() || !FieldIndex)
        continue;

      uint64_t Field = FieldIndex->getValue().getLimitedValue();
      if (Field >= ST->getNumElements())
        continue;

      // Keep the first version deliberately narrow: only ordinary AS0,
      // inbounds, direct struct-field GEPs with constant {0, field} indices.
      Candidates.push_back(GEP);
    }
  }

  unsigned Rewritten = 0;
  for (GetElementPtrInst *GEP : Candidates) {
    if (!GEP->getParent())
      continue;
    if (SelectRng.range(100) >= Cfg.prob)
      continue;

    auto *ST = cast<StructType>(GEP->getSourceElementType());
    auto *FieldIndex = cast<ConstantInt>(GEP->getOperand(2));
    unsigned Field = static_cast<unsigned>(
        FieldIndex->getValue().getLimitedValue(ST->getNumElements()));
    const StructLayout *Layout = DL.getStructLayout(ST);
    uint64_t ByteOffset = Layout->getElementOffset(Field);

    IntegerType *IndexTy = DL.getIndexType(F.getContext(), GEP->getPointerAddressSpace());
    if (!IndexTy)
      continue;
    unsigned IndexBits = IndexTy->getBitWidth();
    if (IndexBits < 64 && ByteOffset >= (uint64_t(1) << IndexBits))
      continue;

    IRBuilder<> B(GEP);
    Value *Offset = ConstantInt::get(IndexTy, ByteOffset);
    auto *ByteGEP = cast<GetElementPtrInst>(B.CreateInBoundsGEP(
        Type::getInt8Ty(F.getContext()), GEP->getPointerOperand(), Offset,
        GEP->getName() + ".field"));

    ByteGEP->setDebugLoc(GEP->getDebugLoc());
    ByteGEP->copyMetadata(*GEP);
    GEP->replaceAllUsesWith(ByteGEP);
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
