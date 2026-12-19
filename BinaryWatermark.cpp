#include "llvm/Transforms/Obfuscator/BinaryWatermark.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"

#include "llvm/ADT/Triple.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/ModuleUtils.h"
#include "llvm/Support/ErrorHandling.h"

using namespace llvm;

bool llvm::addBinaryWatermark(Module &M) {
  if (ObfWatermark.empty())
    return false;

  // Keep the payload deliberately small and printable. This is provenance
  // metadata, not a place for secrets or arbitrary binary data.
  if (ObfWatermark.size() > 128)
    report_fatal_error("-obf-watermark accepts at most 128 bytes",
                       /*gen_crash_diag=*/false);
  for (unsigned char C : ObfWatermark) {
    if (C < 0x20 || C > 0x7e)
      report_fatal_error("-obf-watermark must contain printable ASCII only",
                         /*gen_crash_diag=*/false);
  }

  constexpr StringLiteral Name = "__obf_binary_watermark";
  if (GlobalVariable *Existing = M.getGlobalVariable(Name, true)) {
    auto *Data = dyn_cast_or_null<ConstantDataArray>(Existing->getInitializer());
    if (Data && Data->isString() && Data->getAsCString() == ObfWatermark)
      return false;
    report_fatal_error("module already contains a different __obf_binary_watermark",
                       /*gen_crash_diag=*/false);
  }

  LLVMContext &C = M.getContext();
  Constant *Payload = ConstantDataArray::getString(C, ObfWatermark, true);
  auto *Watermark = new GlobalVariable(
      M, Payload->getType(), /*isConstant=*/true,
      GlobalValue::PrivateLinkage, Payload, Name);
  Watermark->setAlignment(Align(1));
  Watermark->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
  Watermark->setVisibility(GlobalValue::HiddenVisibility);

  const Triple TT(M.getTargetTriple());
  if (TT.isOSBinFormatMachO())
    Watermark->setSection("__DATA,__obfwm");
  else if (TT.isOSBinFormatCOFF())
    Watermark->setSection(".rdata$obfwm");
  else
    Watermark->setSection(".rodata.obfwm");

  // llvm.compiler.used prevents LLVM's global DCE from discarding the marker.
  // The linker may still remove it under aggressive post-link stripping/GC.
  appendToCompilerUsed(M, {Watermark});
  M.addModuleFlag(Module::Warning, "obf.binary-watermark.version", 1);
  return true;
}
