#pragma once

namespace llvm {
class Module;

/// Embed a provenance watermark in the output module when -obf-watermark is set.
/// Returns true when a new watermark global was added.
bool addBinaryWatermark(Module &M);

} // namespace llvm
