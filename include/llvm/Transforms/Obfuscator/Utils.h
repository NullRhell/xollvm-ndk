#pragma once
#include "llvm/Transforms/Obfuscator/Rng.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContext.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Value.h"
#include "llvm/IR/Instructions.h"
#include <unordered_map>
#include <vector>
#include <string>




namespace llvm::obf {

	// ----------------------------------------------------------------------
	// Obfuscator-generated function marker
	//
	// Functions the obfuscator synthesizes mid-pipeline (e.g. the VM's
	// __vm_engine interpreter, handler thunks, anti-debug/crypto helpers)
	// must never be re-driven by ObfuscationFunctionDriverPass: they carry
	// no source annotation, and re-running analyses/passes on them is at
	// best wasteful and at worst fatal (the 100k+ instruction VM engine).
	//
	// LLVM's function-pass adaptor iterates the module's function list, and
	// on LLVM 23 it visits functions appended during that same iteration, so
	// the driver would otherwise pick up these generated functions. We tag
	// them at creation and early-return for them at the driver entry.
	constexpr const char* GeneratedFnAttr = "obf-generated";

	inline void markObfGenerated(llvm::Function& F) {
		F.addFnAttr(GeneratedFnAttr);
	}
	inline bool isObfGenerated(const llvm::Function& F) {
		return F.hasFnAttribute(GeneratedFnAttr);
	}

	// Extracted user-code helpers (outline/fpart/foutline) keep this marker so
	// later indirection passes can still rewrite their globals and calls.
	constexpr const char* ExtractedFnAttr = "obf-extracted";

	inline void markObfExtracted(llvm::Function& F) {
		F.addFnAttr(ExtractedFnAttr);
	}
	inline bool isObfExtracted(const llvm::Function& F) {
		return F.hasFnAttribute(ExtractedFnAttr);
	}

	// LLVM's verifier rejects a function that carries both alwaysinline and
	// noinline. Generated thunks/helpers copy or inherit caller attributes, so
	// every site that stamps NoInline must first drop AlwaysInline/InlineHint.
	inline void markObfNoInline(llvm::Function& F) {
		F.removeFnAttr(llvm::Attribute::AlwaysInline);
		F.removeFnAttr(llvm::Attribute::InlineHint);
		F.addFnAttr(llvm::Attribute::NoInline);
	}

	// ----------------------------------------------------------------------
	// Version-agnostic "is this block terminated?" check.
	//
	// LLVM 23 added BasicBlock::hasTerminator() and changed getTerminator()
	// to require a well-formed block (llvm/llvm-project#189416): in a Release
	// build its assert compiles out, so `!getTerminator()` no longer detects
	// an unterminated block. hasTerminator() does NOT exist on LLVM 22, so we
	// spell out its definition here — non-empty and last instruction is a
	// terminator — which is stable across LLVM 22 and 23 and sidesteps the
	// getTerminator() trap entirely. Use this instead of either API.
	inline bool hasTerminatorCompat(const llvm::BasicBlock& BB) {
		return !BB.empty() && BB.back().isTerminator();
	}
	inline bool hasTerminatorCompat(const llvm::BasicBlock* BB) {
		return BB && hasTerminatorCompat(*BB);
	}

	// ----------------------------------------------------------------------
	// discard-value-names identity
	//
	// Release Clang sets LLVMContext::shouldDiscardValueNames(), so
	// Instruction / BasicBlock / AllocaInst / Argument names become "".
	// GlobalValue names (Function, GlobalVariable) are preserved. Never
	// look up a non-global value by getName(). Tag obfuscator artifacts
	// with metadata, which survives discarded names, and reuse the
	// returned pointer.
	constexpr const char* ObfInstTagMD = "obf.tag";
	constexpr const char* ObfBBTagMD = "obf.bb";

	inline void tagObfInst(llvm::Instruction& I, llvm::StringRef Tag) {
		llvm::LLVMContext& C = I.getContext();
		I.setMetadata(ObfInstTagMD,
			llvm::MDNode::get(C, llvm::MDString::get(C, Tag)));
	}

	inline llvm::StringRef getObfInstTag(const llvm::Instruction& I) {
		if (llvm::MDNode* MD = I.getMetadata(ObfInstTagMD)) {
			if (MD->getNumOperands() > 0) {
				if (auto* S = llvm::dyn_cast_or_null<llvm::MDString>(MD->getOperand(0)))
					return S->getString();
			}
		}
		return {};
	}

	inline bool hasObfInstTag(const llvm::Instruction& I) {
		return I.getMetadata(ObfInstTagMD) != nullptr;
	}

	inline bool hasObfInstTag(const llvm::Instruction& I, llvm::StringRef Tag) {
		return getObfInstTag(I) == Tag;
	}

	inline bool hasObfInstTagPrefix(const llvm::Instruction& I, llvm::StringRef Prefix) {
		return getObfInstTag(I).starts_with(Prefix);
	}

	inline void tagObfBB(llvm::BasicBlock& BB, llvm::StringRef Tag) {
		if (llvm::Instruction* T = BB.getTerminator()) {
			llvm::LLVMContext& C = BB.getContext();
			T->setMetadata(ObfBBTagMD,
				llvm::MDNode::get(C, llvm::MDString::get(C, Tag)));
		}
	}

	inline llvm::StringRef getObfBBTag(const llvm::BasicBlock& BB) {
		const llvm::Instruction* T = BB.getTerminator();
		if (!T)
			return {};
		if (llvm::MDNode* MD = T->getMetadata(ObfBBTagMD)) {
			if (MD->getNumOperands() > 0) {
				if (auto* S = llvm::dyn_cast_or_null<llvm::MDString>(MD->getOperand(0)))
					return S->getString();
			}
		}
		return {};
	}

	inline bool hasObfBBTag(const llvm::BasicBlock& BB, llvm::StringRef Tag) {
		return getObfBBTag(BB) == Tag;
	}

	inline bool hasObfBBTag(const llvm::BasicBlock& BB) {
		const llvm::Instruction* T = BB.getTerminator();
		return T && T->getMetadata(ObfBBTagMD);
	}

	inline llvm::AllocaInst* findTaggedAlloca(llvm::Function& F, llvm::StringRef Tag,
		llvm::Type* Ty = nullptr) {
		for (llvm::BasicBlock& BB : F) {
			for (llvm::Instruction& I : BB) {
				auto* AI = llvm::dyn_cast<llvm::AllocaInst>(&I);
				if (!AI)
					continue;
				if (!hasObfInstTag(*AI, Tag))
					continue;
				if (Ty && AI->getAllocatedType() != Ty)
					continue;
				return AI;
			}
		}
		return nullptr;
	}

	std::vector<std::string> readAnnotations(llvm::Function* F);

	llvm::Value* getObfEntropyI32(llvm::IRBuilder<>& B);

	llvm::Value* getObfEntropyI32Stable(llvm::IRBuilder<>& B);

	llvm::AllocaInst* ensureEntropyAllocaAtEntryBegin(Function& F);

	llvm::Value* getSDiffEntropyI32(IRBuilder<>& B, Value* AnchorPtr);


	// Create (or reuses) a per-function volatile i32 slot used as an 'optimizer-resistant'
	// entropy anchor. The slot is initialized in the entry block.
	AllocaInst* getOrCreateVolatileI32Slot(Function& F, StringRef Name, Rng& R);

	// Builds a value that is *runtime equal to 0* but cannot be folded dur to volatile loads.
	Value* makeRuntimeZero(IRBuilder<>& B, AllocaInst* VolSlot, unsigned BitWidth, Rng& R, StringRef Tag);

	// Optionally mixes runtime-zero into V via XOR (preserves semantics).
	Value* xorWithRuntimeZero(IRBuilder<>& B, Value* V, AllocaInst* VolSlot, Rng& R, StringRef Tag, unsigned Prob = 50);


	// Best insertion point for new allocas in entry (after PHI/Dbg/Alloca group).
	llvm::Instruction* getAllocaIP(llvm::Function& F);

	// Strategy A helper: localize reg2mem only for CFG safety (PHIs + escaping regs), then mem2reg after.
	// - Demotes PHIs + escaping regs into fresh entry allocas.
	// - Adds an entry initialization store (null) for each new alloca to prevent undef/UB on "imaginary" CFG paths.
	// - Returns the list of newly created allocas so the caller can mem2reg them after CFG rewrite.
	bool demoteForCFGChange(llvm::Function& F, llvm::SmallVectorImpl<llvm::AllocaInst*>& OutNewAllocas);
	bool promoteDemotedAllocas(llvm::Function& F, llvm::ArrayRef<llvm::AllocaInst*> NewAllocas);


	// global SSA/dominance repair (reg2mem)
	bool repairSSA(Function& F);


	// ----------------------------------------------------------------------
	// Pass skip channel
	//
	// A pass that decides to bail out (e.g. eligibility check failed,
	// candidate set empty) records a structured skip reason via this helper.
	// The driver reads `FOC.PassSkipReasons` after the pass returns and:
	//   - marks the IRBudget record as Skipped + SkipReason
	//   - flushes into the per-pass JSON report
	//   - aborts with report_fatal_error when `-obf-no-skips` is enabled
	//
	// `passId` should be the canonical pass id (e.g. "vm", "flattening").
	// `reason` should be a short stable token (e.g. "eh_unsupported",
	// "callbr", "too_few_blocks") suitable for matching in tests.
	// Repeated calls for the same passId on the same function overwrite
	// the previous reason (last wins).
	void recordObfPassSkip(llvm::FunctionObfContext& FOC,
		llvm::StringRef passId,
		llvm::StringRef reason);

	// Runtime-derived i64 key from a constructor/function stack alloca.
	llvm::Value* deriveRuntimePtrKey(llvm::IRBuilder<>& B, llvm::obf::Rng& R,
		llvm::StringRef Tag);

	// Opaque i64 zero from >= 6 rotating identities (never a single x*(x+1)&1).
	llvm::Value* opaqueZeroDiverse64(llvm::IRBuilder<>& B, llvm::obf::Rng& R,
		llvm::StringRef Tag);

	// MBA/opaque encoding of a constant integer so the raw immediate is gone.
	llvm::Value* hideConstantInt(llvm::IRBuilder<>& B, llvm::obf::Rng& R,
		llvm::Type* Ty, uint64_t Value, llvm::StringRef Tag);

	// Copy the parent's obfuscation config onto an extracted helper, drop
	// extraction passes, and immediately apply indirection/structaccess so
	// globals and external calls cannot leak from unvisited helpers.
	void obfuscateExtractedHelper(llvm::Function& Parent, llvm::Function& Helper,
		llvm::FunctionAnalysisManager& AM);

} // namespace llvm::obf

