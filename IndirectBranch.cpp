#include "llvm/Transforms/Obfuscator/IndirectBranch.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/EHUtils.h"
#include "llvm/Transforms/Obfuscator/EncryptedPtrTable.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

#include <cctype>
#include <string>

using namespace llvm;

#define DEBUG_TYPE "indbr"

STATISTIC(IndBrConverted, "Number of direct branches converted to indirectbr");

namespace {

	static std::string symSuffix(const Function& F) {
		std::string N = F.getName().str();
		if (N.empty()) {
			unsigned Idx = 0;
			for (const Function& G : *F.getParent()) {
				if (&G == &F)
					break;
				++Idx;
			}
			N = "anon." + std::to_string(Idx);
		}
		for (char& C : N) {
			unsigned char U = static_cast<unsigned char>(C);
			if (!(std::isalnum(U) || C == '_' || C == '.'))
				C = '_';
		}
		return N;
	}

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
		if (!splitCriticalEdges(Term, SplitTerms))
			continue;
		if (!SplitTerms.empty())
			SplitAny = true;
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

	DenseMap<BasicBlock*, unsigned> SlotOf;
	SmallVector<Constant*, 32> Ptrs;
	auto slotOf = [&](BasicBlock* BB) -> unsigned {
		auto It = SlotOf.find(BB);
		if (It != SlotOf.end())
			return It->second;
		unsigned Idx = (unsigned)Ptrs.size();
		Ptrs.push_back(BlockAddress::get(&F, BB));
		SlotOf[BB] = Idx;
		return Idx;
	};
	for (const BranchSite& S : Sites) {
		slotOf(S.Succ0);
		if (S.Succ1)
			slotOf(S.Succ1);
	}

	std::string Name = "indbr." + symSuffix(F);
	uint64_t Key = Ctx.R.fork("key").u64();
	llvm::obf::EncryptedPtrTable Table;
	if (Cfg.moduleScope) {
		uint64_t ModKey = llvm::obf::mix64(Ctx.MasterSeed ^ llvm::obf::fnv1a64("indbr.module"));
		Table = llvm::obf::EncryptedPtrTable::buildModuleTable(
			*F.getParent(), "indbr", ModKey, Ptrs);
		if (Table.empty()) {
			if (ObfVerbose)
				errs() << "[indbr] " << F.getName()
				       << ": module table full, using a per-function table\n";
			Table = llvm::obf::EncryptedPtrTable::buildFunctionTable(
				*F.getParent(), Name, Key, Ptrs);
		}
	} else {
		Table = llvm::obf::EncryptedPtrTable::buildFunctionTable(
			*F.getParent(), Name, Key, Ptrs);
	}
	if (Table.empty())
		return PreservedAnalyses::all();

	unsigned Converted = 0;
	for (const BranchSite& S : Sites) {
		IRBuilder<> B(S.Term);
		Value* Addr = Table.decrypt(B, slotOf(S.Succ0), "indbr");
		SmallVector<BasicBlock*, 2> Dests;
		Dests.push_back(S.Succ0);
		if (S.Succ1) {
			Value* FAddr = Table.decrypt(B, slotOf(S.Succ1), "indbr.f");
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

	Table.arm(F);

	if (ObfVerbose)
		errs() << "[indbr] " << F.getName() << ": indirectbr " << Converted
		       << " branch(es), " << Ptrs.size() << " target(s), scope="
		       << (Cfg.moduleScope ? "module" : "function") << "\n";

	return Converted ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
