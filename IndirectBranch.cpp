#include "llvm/Transforms/Obfuscator/IndirectBranch.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/EHUtils.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

#include <cstdint>
#include <string>

using namespace llvm;

#define DEBUG_TYPE "indbr"

STATISTIC(IndBrConverted, "Number of direct branches converted to indirectbr");

namespace {


	static bool blockIsEH(const BasicBlock* BB) {
		return BB && (BB->isEHPad() || llvm::obf::isInEHRegion(BB));
	}

	// A direct branch we can turn into indirectbr. EH pads, invoke/catchpad
	// edges, and blocks that are only reachable through EH are left alone:
	// indirectbr cannot enter an EH pad, and Windows funclets cannot be left
	// by an indirect branch.
	static bool isEligibleBranch(Instruction* Term) {
		if (!obfIsBranch(Term))
			return false;
		BasicBlock* BB = Term->getParent();
		if (blockIsEH(BB))
			return false;
		if (Term->getNumSuccessors() == 0)
			return false;
		for (unsigned i = 0, e = Term->getNumSuccessors(); i != e; ++i) {
			BasicBlock* S = Term->getSuccessor(i);
			if (blockIsEH(S))
				return false;
		}
		return true;
	}

	// Split critical edges before the terminator becomes an indirectbr.
	// LLVM cannot always split an indirectbr edge later, and a PHI copy on a
	// critical edge needs a real block to land in. Returns false if a critical
	// edge could not be split (caller skips this site; any edges already split
	// are semantics-preserving).
	static bool splitCriticalEdges(Instruction* Term,
		SmallVectorImpl<Instruction*>& ExtraTerms) {
		for (unsigned i = 0; i < Term->getNumSuccessors(); ++i) {
			if (!isCriticalEdge(Term, i))
				continue;
			BasicBlock* Mid = SplitCriticalEdge(
				Term, i, CriticalEdgeSplittingOptions(), "indbr.crit");
			if (!Mid || !llvm::obf::hasTerminatorCompat(Mid))
				return false;
			Instruction* NewTerm = Mid->getTerminator();
			if (!obfIsUnconditionalBranch(NewTerm))
				return false;
			ExtraTerms.push_back(NewTerm);
		}
		return true;
	}

	struct BranchSite {
		Instruction* Term = nullptr;
		Value* Cond = nullptr; // null => unconditional
		BasicBlock* Succ0 = nullptr;
		BasicBlock* Succ1 = nullptr; // null => unconditional
	};

	static bool buildSite(Instruction* Term, BranchSite& Out) {
		if (!isEligibleBranch(Term))
			return false;
		Out.Term = Term;
		if (obfIsUnconditionalBranch(Term)) {
			Out.Cond = nullptr;
			Out.Succ0 = Term->getSuccessor(0);
			Out.Succ1 = nullptr;
			return Out.Succ0 != nullptr;
		}
		if (Term->getNumSuccessors() < 2)
			return false;
		Out.Cond = obfBranchCondition(Term);
		Out.Succ0 = Term->getSuccessor(0);
		Out.Succ1 = Term->getSuccessor(1);
		return Out.Cond && Out.Succ0 && Out.Succ1;
	}

	/// Encode a single block address through a volatile stack cell. Each
	/// destination gets its own cell and key; indbr has no pointer table,
	/// initializer, global guard, or shared storage with the other passes.
	static Value* decodeBlockAddress(IRBuilder<>& B, Function& F,
			BasicBlock* Dest, uint64_t Key, StringRef Tag) {
		if (!Key)
			Key = 0x9e3779b97f4a7c15ull;
		LLVMContext& C = F.getContext();
		Type* I64 = Type::getInt64Ty(C);
		Instruction* IP = &*F.getEntryBlock().getFirstInsertionPt();
		IRBuilder<> EntryB(IP);
		AllocaInst* Cell = EntryB.CreateAlloca(I64, nullptr,
			(Tag + ".cell").str());
		Cell->setAlignment(Align(8));

		Value* Raw = B.CreatePtrToInt(BlockAddress::get(&F, Dest), I64,
			(Tag + ".raw").str());
		Value* Encoded = B.CreateXor(Raw, ConstantInt::get(I64, Key),
			(Tag + ".encoded").str());
		StoreInst* Store = B.CreateStore(Encoded, Cell);
		Store->setVolatile(true);
		Store->setAlignment(Align(8));
		LoadInst* Loaded = B.CreateLoad(I64, Cell, (Tag + ".loaded").str());
		Loaded->setVolatile(true);
		Loaded->setAlignment(Align(8));
		Value* Decoded = B.CreateXor(Loaded, ConstantInt::get(I64, Key),
			(Tag + ".decoded").str());
		return B.CreateIntToPtr(Decoded, PointerType::getUnqual(C),
			(Tag + ".address").str());
	}

} // namespace

PreservedAnalyses IndirectBranchPass::run(Function& F, FunctionAnalysisManager& AM) {
	if (F.isDeclaration() || llvm::obf::isObfGenerated(F))
		return PreservedAnalyses::all();

	llvm::obf::FuncPassCtx Ctx(F, AM, "indbr");
	auto PC = Ctx.OC.getPassConfig("indbr");
	if (!PC || !PC->enabled)
		return PreservedAnalyses::all();

	IndirectSiteConfig Cfg = IndirectSiteConfig::fromPassConfig(*PC, "indbr");
	if (!Cfg.validate("indbr")) {
		llvm::obf::recordObfPassSkip(*AM.getResult<FunctionObfContextAnalysis>(F),
			"indbr", "invalid_config");
		return PreservedAnalyses::all();
	}
	if (!Cfg.enable || Cfg.prob <= 0)
		return PreservedAnalyses::all();

	const DataLayout &DL = F.getParent()->getDataLayout();
	if (DL.getPointerSizeInBits(0) != 64 || DL.isNonIntegralAddressSpace(0)) {
		if (ObfVerbose)
			errs() << "[indbr] " << F.getName()
			       << ": per-edge stack decoding requires integral 64-bit pointers\n";
		return PreservedAnalyses::all();
	}

	if (Cfg.moduleScope) {
		errs() << "[indbr] " << F.getName()
		       << ": scope=module is unsupported by per-edge stack decoding; use scope=function\n";
		return PreservedAnalyses::all();
	}

	llvm::obf::Rng SelectRng = Ctx.R.fork("select");

	SmallVector<Instruction*, 32> Candidates;
	for (BasicBlock& BB : F) {
		if (!llvm::obf::hasTerminatorCompat(BB))
			continue;
		Instruction* Term = BB.getTerminator();
		if (!isEligibleBranch(Term))
			continue;
		if (SelectRng.range(100) >= (uint32_t)Cfg.prob)
			continue;
		Candidates.push_back(Term);
		if (Cfg.maxSites && Candidates.size() >= Cfg.maxSites)
			break;
	}
	if (Candidates.empty()) {
		if (ObfVerbose)
			errs() << "[indbr] " << F.getName() << ": no eligible branches\n";
		return PreservedAnalyses::all();
	}

	bool SplitAny = false;
	SmallVector<BranchSite, 32> Sites;
	Sites.reserve(Candidates.size());
	for (Instruction* Term : Candidates) {
		SmallVector<Instruction*, 4> SplitTerms;
		const bool EdgesReady = splitCriticalEdges(Term, SplitTerms);
		if (!SplitTerms.empty())
			SplitAny = true;
		if (!EdgesReady)
			continue;
		// Re-read successors after any splits.
		BranchSite S;
		if (!buildSite(Term, S))
			continue;
		Sites.push_back(S);
		for (Instruction* ET : SplitTerms) {
			BranchSite ES;
			if (buildSite(ET, ES))
				Sites.push_back(ES);
		}
	}
	if (Sites.empty()) {
		if (ObfVerbose)
			errs() << "[indbr] " << F.getName()
			       << ": branches skipped (critical-edge or EH)\n";
		// A failed conversion can still have split a critical edge. That
		// split is semantics-preserving, but the CFG did change.
		return SplitAny ? PreservedAnalyses::none() : PreservedAnalyses::all();
	}



	unsigned Converted = 0;
	for (const BranchSite& S : Sites) {
		IRBuilder<> B(S.Term);
		std::string SiteTag = "indbr.site." + std::to_string(Converted);
		uint64_t Key0 = Ctx.R.fork(SiteTag + ".target0").u64();
		Value* Addr = decodeBlockAddress(B, F, S.Succ0, Key0, "indbr");
		SmallVector<BasicBlock*, 2> Dests;
		Dests.push_back(S.Succ0);
		if (S.Succ1) {
			uint64_t Key1 = Ctx.R.fork(SiteTag + ".target1").u64();
			Value* FAddr = decodeBlockAddress(B, F, S.Succ1, Key1, "indbr.f");
			Addr = B.CreateSelect(S.Cond, Addr, FAddr, "indbr.sel");
			if (S.Succ1 != S.Succ0)
				Dests.push_back(S.Succ1);
		}
		IndirectBrInst* IBr = B.CreateIndirectBr(Addr, Dests.size());
		for (BasicBlock* D : Dests)
			IBr->addDestination(D);
		if (S.Term->getDebugLoc())
			IBr->setDebugLoc(S.Term->getDebugLoc());
		S.Term->eraseFromParent();
		++Converted;
		++IndBrConverted;
	}


	if (ObfVerbose)
		errs() << "[indbr] " << F.getName() << ": indirectbr " << Converted
		       << " branch(es), encoding=per-edge-stack\n";

	return Converted ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
