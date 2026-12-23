#include "llvm/Transforms/Obfuscator/ArchaicWatermark.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"

using namespace llvm;

namespace {

constexpr unsigned kMaxWatermarkBytes = 4096;

static bool isPrintableWatermark(StringRef Text) {
  if (Text.empty() || Text.size() > kMaxWatermarkBytes)
    return false;
  for (unsigned char C : Text) {
    if (C == 0 || (C < 0x20 && C != '\n' && C != '\r' && C != '\t') ||
        C > 0x7e)
      return false;
  }
  return true;
}

static void setWatermarkSection(GlobalVariable *GV, const Module &M) {
  const Triple TT(M.getTargetTriple());
  if (TT.isOSBinFormatMachO())
    GV->setSection("__DATA,__archwm");
  else if (TT.isOSBinFormatCOFF())
    GV->setSection(".rdata$archwm");
  else
    GV->setSection(".rodata.archwm");
}

static void markWatermarkGlobal(GlobalVariable *GV) {
  GV->setMetadata("obf.watermark", MDNode::get(GV->getContext(), {}));
  GV->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
  GV->setAlignment(Align(1));
}

static GlobalVariable *getOrCreateFunctionWatermark(Module &M, StringRef Text) {
  const std::string Name =
      (".obf.wm." + Twine::utohexstr(hash_value(Text))).str();
  if (GlobalVariable *Existing = M.getGlobalVariable(Name, true)) {
    auto *Data = dyn_cast_or_null<ConstantDataArray>(Existing->getInitializer());
    if (Data && Data->isString() && Data->getAsCString() == Text)
      return Existing;
  }

  LLVMContext &C = M.getContext();
  Constant *Payload = ConstantDataArray::getString(C, Text, /*AddNull=*/true);
  auto *Watermark = new GlobalVariable(
      M, Payload->getType(), /*isConstant=*/true, GlobalValue::PrivateLinkage,
      Payload, Name);
  markWatermarkGlobal(Watermark);
  setWatermarkSection(Watermark, M);
  appendToCompilerUsed(M, {Watermark});
  return Watermark;
}

static Instruction *getAnchorInsertPoint(BasicBlock &Entry) {
  Instruction *InsertPt = Entry.getTerminator();
  for (Instruction &I : Entry) {
    if (isa<PHINode>(I) || isa<AllocaInst>(I) || I.isDebugOrPseudoInst())
      continue;
    InsertPt = &I;
    break;
  }
  return InsertPt;
}

static bool functionAlreadyWatermarked(const Function &F) {
  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      if (llvm::obf::hasObfInstTagPrefix(I, "obf.wm") ||
          I.getName().starts_with("obf.wm."))
        return true;
    }
  }
  return false;
}

static StringRef resolveWatermarkText(const PassConfig &PC) {
  if (auto It = PC.params.find("text"); It != PC.params.end())
    return It->second;
  if (auto It = PC.params.find("msg"); It != PC.params.end())
    return It->second;
  if (auto It = PC.params.find("value"); It != PC.params.end())
    return It->second;
  return ObfWatermark;
}

} // namespace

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
  Watermark->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
  Watermark->setMetadata("obf.watermark", MDNode::get(C, {}));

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
  llvm::obf::markObfNoInline(*Sink);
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
  llvm::obf::markObfNoInline(*Ctor);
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

PreservedAnalyses FunctionWatermarkPass::run(Function &F,
                                             FunctionAnalysisManager &AM) {
  if (F.isDeclaration() || F.empty() || llvm::obf::isObfGenerated(F))
    return PreservedAnalyses::all();
  if (F.getName().starts_with("__archaic_watermark"))
    return PreservedAnalyses::all();

  llvm::obf::FuncPassCtx PassCtx(F, AM, "watermark");
  auto PC = PassCtx.OC.getPassConfig("watermark");
  if (!PC)
    return PreservedAnalyses::all();

  auto &FOC = *AM.getResult<FunctionObfContextAnalysis>(F);
  if (F.hasFnAttribute(Attribute::Naked)) {
    llvm::obf::recordObfPassSkip(FOC, "watermark", "naked");
    return PreservedAnalyses::all();
  }

  if (functionAlreadyWatermarked(F))
    return PreservedAnalyses::all();

  const std::string Text = resolveWatermarkText(*PC).str();
  if (Text.empty()) {
    errs() << "warning: watermark: no text for function '" << F.getName()
           << "' (set text=/msg=/value= or -obf-watermark); skipping\n";
    llvm::obf::recordObfPassSkip(FOC, "watermark", "empty_text");
    return PreservedAnalyses::all();
  }
  if (!isPrintableWatermark(Text)) {
    errs() << "warning: watermark: text for function '" << F.getName()
           << "' must be 1..4096 printable ASCII bytes (plus tab/newline); "
              "skipping\n";
    llvm::obf::recordObfPassSkip(FOC, "watermark", "invalid_text");
    return PreservedAnalyses::all();
  }

  Module &M = *F.getParent();
  GlobalVariable *Watermark = getOrCreateFunctionWatermark(M, Text);

  BasicBlock &Entry = F.getEntryBlock();
  Instruction *InsertPt = getAnchorInsertPoint(Entry);
  if (!InsertPt)
    return PreservedAnalyses::all();

  IRBuilder<> B(InsertPt);
  Type *PtrTy = PointerType::getUnqual(F.getContext());
  AllocaInst *Slot = B.CreateAlloca(PtrTy, nullptr, "obf.wm.slot");
  llvm::obf::tagObfInst(*Slot, "obf.wm.slot");
  Slot->setAlignment(Align(8));

  Value *Zero = B.getInt32(0);
  Value *Ptr = B.CreateInBoundsGEP(Watermark->getValueType(), Watermark,
                                   {Zero, Zero}, "obf.wm.ptr");
  if (auto *PtrI = dyn_cast<Instruction>(Ptr))
    llvm::obf::tagObfInst(*PtrI, "obf.wm.ptr");
  StoreInst *Anchor = B.CreateStore(Ptr, Slot);
  llvm::obf::tagObfInst(*Anchor, "obf.wm.store");
  Anchor->setVolatile(true);

  return PreservedAnalyses::none();
}
