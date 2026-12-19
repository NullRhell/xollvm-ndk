#pragma once

namespace llvm {
class Module;

/// Embed an Obfusheader-style, decompiler-visible watermark in a module.
/// The optional marker is retained through a global constructor and a
/// volatile read in a noinline anchor function. Returns true when inserted.
bool addArchaicWatermark(Module &M);
} // namespace llvm
