#include "llvm/Transforms/Obfuscator/ArchaicWatermark.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"

#include "llvm/TargetParser/Triple.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"
#include "llvm/Support/ErrorHandling.h"

using namespace llvm;

bool llvm::addArchaicWatermark(Module &M) {
  if (ObfWatermark.empty())
    return false;

  if (ObfWatermark.size() > 4096)
    report_fatal_error("-obf-watermark accepts at most 4096 bytes",
                       /*gen_crash_diag=*/false);
  for (unsigned char C : ObfWatermark) {
    if (C == 0 || (C < 0x20 && C != '\n' && C != '\r' && C != '\t') ||
        C > 0x7e)
      report_fatal_error(
          "-obf-watermark accepts printable ASCII plus newline/tab only",
          /*gen_crash_diag=*/false);
  }

  constexpr StringLiteral DataName = "__archaic_watermark";
  constexpr StringLiteral SinkName = "__archaic_watermark_sink";
  constexpr StringLiteral CtorName = "__archaic_watermark_ctor";

  if (GlobalVariable *Existing = M.getGlobalVariable(DataName, true)) {
    auto *Data = dyn_cast_or_null<ConstantDataArray>(Existing->getInitializer());
    if (Data && Data->isString() && Data->getAsCString() == ObfWatermark)
      return false;
    report_fatal_error("module already contains a different Archaic watermark",
                       /*gen_crash_diag=*/false);
  }
  if (M.getFunction(SinkName) || M.getFunction(CtorName))
    report_fatal_error("Archaic watermark anchor symbol collision",
                       /*gen_crash_diag=*/false);

  LLVMContext &C = M.getContext();
  Constant *Payload = ConstantDataArray::getString(C, ObfWatermark, true);
  auto *Watermark = new GlobalVariable(
      M, Payload->getType(), /*isConstant=*/true,
      GlobalValue::PrivateLinkage, Payload, DataName);
  Watermark->setAlignment(Align(1));
  Watermark->setVisibility(GlobalValue::HiddenVisibility);

  const Triple TT(M.getTargetTriple());
  if (TT.isOSBinFormatMachO())
    Watermark->setSection("__DATA,__archwm");
  else if (TT.isOSBinFormatCOFF())
    Watermark->setSection(".rdata$archwm");
  else
    Watermark->setSection(".rodata.archwm");

  // A noinline sink performs one volatile byte read. The call chain is
  // reachable from llvm.global_ctors, so the optimizer and linker see a real
  // reference, while the application-visible state and return values remain
  // untouched. Runtime cost is one call and one byte read at process startup.
  FunctionType *SinkTy = FunctionType::get(Type::getVoidTy(C), {PointerType::getUnqual(C)}, false);
  Function *Sink = Function::Create(
      SinkTy, GlobalValue::InternalLinkage, SinkName, M);
  Sink->addFnAttr(Attribute::NoInline);
  Sink->addFnAttr(Attribute::OptimizeNone);
  {
    BasicBlock *Entry = BasicBlock::Create(C, "entry", Sink);
    IRBuilder<> B(Entry);
    Value *Byte = B.CreateLoad(Type::getInt8Ty(C), Sink->getArg(0), "watermark.byte");
    cast<LoadInst>(Byte)->setVolatile(true);
    B.CreateRetVoid();
  }

  FunctionType *CtorTy = FunctionType::get(Type::getVoidTy(C), false);
  Function *Ctor = Function::Create(
      CtorTy, GlobalValue::InternalLinkage, CtorName, M);
  Ctor->addFnAttr(Attribute::NoInline);
  {
    BasicBlock *Entry = BasicBlock::Create(C, "entry", Ctor);
    IRBuilder<> B(Entry);
    Value *Zero = B.getInt32(0);
    Value *Ptr = B.CreateInBoundsGEP(
        Payload->getType(), Watermark, {Zero, Zero}, "watermark.ptr");
    B.CreateCall(Sink, {Ptr});
    B.CreateRetVoid();
  }

  appendToGlobalCtors(M, Ctor, 65535);
  appendToCompilerUsed(M, {Watermark, Sink});
  return true;
}
