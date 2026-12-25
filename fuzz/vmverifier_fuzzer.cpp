// ============================================================================
// fuzz/vmverifier_fuzzer.cpp — libFuzzer harness for VMPass_Verifier
//
// verifyBytecode() is documented (VMPass_Verifier.h) as "a standalone free
// function so it can be exercised in unit tests without constructing a full
// VMImpl". It reads only three things off BytecodeEmitter: the raw BC byte
// vector, the four register-file counts (NVR/NVR64/NPR/NFR), and the *values*
// of the BlockIP map (never the BasicBlock* keys themselves — confirmed by
// inspection: the only use is `for (const auto& KV : E.BlockIP)
// BlockStarts.insert(KV.second);`). That means a BytecodeEmitter fit for this
// fuzzer can use throwaway non-null pointers as BlockIP keys and never touch
// CalleeTab/PHIAllocas/ImmLoads*/PtrLoads at all, with no real Module,
// Function or IR required.
//
// What this harness is for: verifyBytecode() is the last line of defense
// between a corrupted/malformed bytecode stream (bit-flip, truncation, a
// future emitter bug) and the runtime interpreter's unchecked reads. Round 2
// and Round 4 of the manual security audit on this project each found a real
// out-of-bounds-read bug reachable through a gap in exactly this kind of
// bounds check (VMPass_Crypto.cpp's bytecode buffer padding, and
// VMPass_Handlers.cpp's CALL-index clamp). This harness's only job is to
// keep throwing adversarial byte streams, register-count configs, and
// BlockIP layouts at verifyBytecode() under ASan so any future regression of
// that bug class (a read past `BC`'s bounds for SOME combination of inputs)
// is caught automatically instead of needing another manual audit round.
//
// The property under test is narrow and absolute: for ANY byte stream and
// ANY combination of the other fields, verifyBytecode() must return (not
// crash, not read out of bounds) — the specific true/false answer it gives
// is not itself interesting to this harness.
//
// Build (see fuzz/CMakeLists.txt or the `fuzz-vmverifier` CI job):
//   clang++ -std=c++17 -fsanitize=address,fuzzer -g -O1 \
//     -I <llvm-include-dir> \
//     fuzz/vmverifier_fuzzer.cpp VMPass_Verifier.cpp -o vmverifier_fuzzer
// ============================================================================

#include "llvm/Transforms/Obfuscator/VMPass_Emitter.h"
#include "llvm/Transforms/Obfuscator/VMPass_ISA.h"
#include "llvm/Transforms/Obfuscator/VMPass_Verifier.h"

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <string>

using namespace llvm;

namespace {

	// A tiny deterministic byte-stream cursor so one fuzzer input can drive
	// every knob verifyBytecode() takes, not just the bytecode buffer.
	struct Cursor {
		const uint8_t* Data;
		size_t Size;
		size_t Pos = 0;

		uint8_t u8() {
			if (Pos >= Size) return 0;
			return Data[Pos++];
		}
		uint32_t u32() {
			uint32_t v = 0;
			for (int i = 0; i < 4; ++i) v |= (uint32_t)u8() << (8 * i);
			return v;
		}
	};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* Data, size_t Size) {
	// Need at least a handful of config bytes before the bytecode itself;
	// anything shorter can't exercise a meaningful combination of knobs.
	if (Size < 8)
		return 0;

	Cursor C{ Data, Size };

	const uint8_t  CTSalt = C.u8();
	const uint32_t SaltFull = C.u32();
	const uint8_t  Flags = C.u8();
	const bool     BlindTargets = (Flags & 0x1) != 0;
	const bool     KeyedDispatch = (Flags & 0x2) != 0;
	const bool     UsePermutedMap = (Flags & 0x4) != 0;

	// Keep register-file sizes in a plausible-but-adversarial range: 0 (so
	// every indexed access must fail closed) up to the full uint8_t range
	// (so a crafted index can sit right at the boundary).
	const uint8_t NVR = C.u8();
	const uint8_t NVR64 = C.u8();
	const uint8_t NPR = C.u8();
	const uint8_t NFR = C.u8();

	BytecodeEmitter E;
	E.NVR = NVR;
	E.NVR64 = NVR64;
	E.NPR = NPR;
	E.NFR = NFR;

	// Remaining bytes are the raw bytecode stream under test.
	E.BC.assign(Data + C.Pos, Data + Size);
	if (E.BC.empty())
		return 0; // verifyBytecode() itself rejects this; nothing to fuzz.

	// BlockIP: verifyBytecode() only reads the *values* (offsets) of this
	// map, never the keys, so throwaway non-null pointers are safe here —
	// no real BasicBlock, Function or Module is ever constructed or
	// dereferenced. IP=0 is always a declared block start (mirrors every
	// real emitter run, where the function's entry point is block 0); a
	// handful of additional "block starts" are derived from the bytecode
	// itself so the fuzzer can discover both valid and bogus branch targets.
	E.BlockIP[reinterpret_cast<BasicBlock*>(0x10)] = 0;
	for (unsigned i = 0; i < 4 && i < E.BC.size(); ++i) {
		uint32_t Off = (uint32_t)E.BC[i] % (uint32_t)E.BC.size();
		E.BlockIP[reinterpret_cast<BasicBlock*>((uintptr_t)(0x100 + i * 8))] = Off;
	}

	VMOpcodeMap OpMap; // default ctor = identity permutation
	if (UsePermutedMap) {
		// Deterministic, fuzzer-seeded "RNG" — just needs a u32() method.
		struct TinyRng {
			uint32_t State;
			uint32_t u32() {
				State = State * 1664525u + 1013904223u;
				return State;
			}
		} Rng{ SaltFull ? SaltFull : 1u };
		OpMap.initPermuted(Rng);
	}

	std::string Err;
	uint32_t BadIP = 0;
	// Return value intentionally ignored: both true and false are
	// legitimate outcomes for adversarial input. What must never happen is
	// a crash or an ASan report from an out-of-bounds access while getting
	// there.
	(void)verifyBytecode(E, CTSalt, OpMap, Err, BadIP,
		SaltFull, BlindTargets, KeyedDispatch);

	return 0;
}
