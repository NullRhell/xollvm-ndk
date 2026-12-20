#include "llvm/Transforms/Obfuscator/IndirectGlobal.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include <cctype>
#include <string>

using namespace llvm;

#define DEBUG_TYPE "indgv"

STATISTIC(IndGvConverted, "Number of global variables made indirect");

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

	static bool nameBlocked(StringRef Name) {
		return Name.starts_with("llvm.") || Name.starts_with(".strenc") ||
		       Name.starts_with("__strenc") || Name.starts_with("strenc.") ||
		       Name.starts_with("__decrypt") || Name.starts_with("__obf_") ||
		       Name.starts_with(".obf.") || Name.starts_with("__vm_") ||
		       Name.starts_with(".vt.") || Name.starts_with(".vtable.");
	}

	// Globals that cannot safely be routed through this function-local resolver:
	// TLS, compiler metadata, strenc-owned buffers, and non-zero address spaces.
	static bool isEligibleGlobal(const GlobalVariable* GV) {
		if (!GV)
			return false;
		if (GV->isThreadLocal())
			return false;
		if (GV->getAddressSpace() != 0)
			return false;
		if (nameBlocked(GV->getName()))
			return false;
		if (GV->hasMetadata("obf.owned.se"))
			return false;
		if (GV->hasSection()) {
			StringRef Sec = GV->getSection();
			if (Sec.starts_with("llvm.") || Sec == "llvm.metadata")
				return false;
		}
		if (GV->hasAppendingLinkage())
			return false;
		// A global with no known size and no initializer that is only a
		// compiler bookmark (llvm.used style) is already filtered by name.
		// Skip opaque types that cannot be the address of a real object the
		// backend can relocate. Pointer-sized inttoptr still works for unsized
		// structs, so this only rejects token/metadata types.
		Type* Ty = GV->getValueType();
		if (Ty->isTokenTy() || Ty->isMetadataTy() || Ty->isLabelTy())
			return false;
		return true;
	}

	static bool containsGV(const Value* V, const GlobalVariable* GV) {
		if (V == GV)
			return true;
		const auto* C = dyn_cast<Constant>(V);
		if (!C)
			return false;
		for (const Use& U : C->operands())
			if (containsGV(U.get(), GV))
				return true;
		return false;
	}

	// Turn a constant expression that mentions GV into instructions, with GV
	// replaced by the resolver-returned pointer. Returns null if the expression is not
	// one we can safely expand (the use is then left direct, which is correct).
	static Value* materialize(Constant* C, IRBuilder<>& B, GlobalVariable* GV,
		Value* Repl) {
		if (C == GV)
			return Repl;
		auto* CE = dyn_cast<ConstantExpr>(C);
		if (!CE)
			return C;
		SmallVector<Value*, 8> Ops;
		Ops.reserve(CE->getNumOperands());
		bool Any = false;
		for (unsigned i = 0, e = CE->getNumOperands(); i != e; ++i) {
			auto* Op = cast<Constant>(CE->getOperand(i));
			if (containsGV(Op, GV)) {
				Value* M = materialize(Op, B, GV, Repl);
				if (!M)
					return nullptr;
				Ops.push_back(M);
				Any = true;
			} else {
				Ops.push_back(Op);
			}
		}
		if (!Any)
			return CE;
		switch (CE->getOpcode()) {
		case Instruction::GetElementPtr: {
			auto* GEP = cast<GEPOperator>(CE);
			ArrayRef<Value*> Idx(Ops.begin() + 1, Ops.end());
			if (GEP->isInBounds())
				return B.CreateInBoundsGEP(GEP->getSourceElementType(), Ops[0], Idx, "indgv.gep");
			return B.CreateGEP(GEP->getSourceElementType(), Ops[0], Idx, "indgv.gep");
		}
		case Instruction::PtrToInt:
			return B.CreatePtrToInt(Ops[0], CE->getType(), "indgv.p2i");
		case Instruction::IntToPtr:
			return B.CreateIntToPtr(Ops[0], CE->getType(), "indgv.i2p");
		case Instruction::AddrSpaceCast:
			return B.CreateAddrSpaceCast(Ops[0], CE->getType(), "indgv.asc");
		case Instruction::BitCast:
			return B.CreateBitCast(Ops[0], CE->getType(), "indgv.bc");
		default:
			return nullptr;
		}
	}

	/// Build a private accessor for this function's selected globals. indgv
	/// owns this resolver; it does not share storage or decoding machinery
	/// with icall or indbr.
	static Function* buildGlobalResolver(Function& Owner,
			ArrayRef<GlobalVariable*> Globals) {
		if (Globals.empty())
			return nullptr;
		Module& M = *Owner.getParent();
		LLVMContext& C = M.getContext();
		Type* I32 = Type::getInt32Ty(C);
		Type* PtrTy = PointerType::getUnqual(C);
		FunctionType* FT = FunctionType::get(PtrTy, {I32}, false);
		std::string Name = "__obf_indgv_resolve." + symSuffix(Owner);
		while (M.getFunction(Name))
			Name += ".x";
		Function* Resolver = Function::Create(
			FT, GlobalValue::PrivateLinkage, Name, M);
		Resolver->addFnAttr(Attribute::NoInline);
		Resolver->addFnAttr(Attribute::OptimizeNone);
		Resolver->addFnAttr(Attribute::NoUnwind);
		llvm::obf::markObfGenerated(*Resolver);
		BasicBlock* Entry = BasicBlock::Create(C, "entry", Resolver);
		BasicBlock* Invalid = BasicBlock::Create(C, "invalid", Resolver);
		Argument* Id = Resolver->getArg(0);
		Id->setName("global.id");
		IRBuilder<> B(Entry);
		SwitchInst* Dispatch = B.CreateSwitch(
			Id, Invalid, static_cast<unsigned>(Globals.size()));
		for (unsigned I = 0; I < Globals.size(); ++I) {
			BasicBlock* Case = BasicBlock::Create(
				C, "global." + std::to_string(I), Resolver);
			IRBuilder<> CB(Case);
			CB.CreateRet(Globals[I]);
			Dispatch->addCase(ConstantInt::get(cast<IntegerType>(I32), I), Case);
		}
		IRBuilder<> IB(Invalid);
		IB.CreateRet(ConstantPointerNull::get(cast<PointerType>(PtrTy)));
		return Resolver;
	}

	static Value* resolveGlobal(IRBuilder<>& B, Function* Resolver,
			unsigned Slot, StringRef Tag) {
		Value* Id = ConstantInt::get(Type::getInt32Ty(B.getContext()), Slot);
		return B.CreateCall(Resolver->getFunctionType(), Resolver, {Id},
			(Tag + ".resolved").str());
	}

	static bool isInsertBarrier(const Instruction* I) {
		if (!I)
			return true;
		if (I->isEHPad())
			return true;
		if (isa<PHINode, LandingPadInst, CatchSwitchInst, FuncletPadInst,
				CatchReturnInst, CleanupReturnInst, ResumeInst>(I))
			return true;
		return false;
	}

	static bool isInlineAsmCall(const Instruction* I) {
		const auto* CB = dyn_cast<CallBase>(I);
		return CB && CB->isInlineAsm();
	}

	// Landingpad / catchswitch clauses are required to be constants. Never
	// rewrite those, and never insert into an EH pad or before a funclet
	// terminator that must be the only instruction in its block.
	static bool useIsRewriteable(const Instruction* I) {
		if (isInsertBarrier(I))
			return false;
		if (isInlineAsmCall(I))
			return false;
		return true;
	}

} // namespace

PreservedAnalyses IndirectGlobalPass::run(Function& F, FunctionAnalysisManager& AM) {
	if (F.isDeclaration() || llvm::obf::isObfGenerated(F))
		return PreservedAnalyses::all();

	llvm::obf::FuncPassCtx Ctx(F, AM, "indgv");
	auto PC = Ctx.OC.getPassConfig("indgv");
	if (!PC || !PC->enabled)
		return PreservedAnalyses::all();

	IndirectSiteConfig Cfg = IndirectSiteConfig::fromPassConfig(*PC, "indgv");
	if (!Cfg.validate("indgv")) {
		llvm::obf::recordObfPassSkip(*AM.getResult<FunctionObfContextAnalysis>(F),
			"indgv", "invalid_config");
		return PreservedAnalyses::all();
	}
	if (!Cfg.enable || Cfg.prob <= 0)
		return PreservedAnalyses::all();

	// Candidate globals are those actually referenced from this function,
	// collected before we emit our own table so the table is not a candidate.
	SmallVector<GlobalVariable*, 16> Used;
	DenseMap<GlobalVariable*, unsigned> Seen;
	auto note = [&](GlobalVariable* GV) {
		if (isEligibleGlobal(GV) && Seen.insert(std::make_pair(GV, 0)).second)
			Used.push_back(GV);
	};
	SmallVector<const Value*, 16> Stack;
	for (BasicBlock& BB : F) {
		for (Instruction& I : BB) {
			for (Use& Op : I.operands()) {
				Value* V = Op.get();
				if (!V)
					continue;
				if (auto* GV = dyn_cast<GlobalVariable>(V)) {
					note(GV);
					continue;
				}
				if (!isa<Constant>(V))
					continue;
				Stack.clear();
				Stack.push_back(V);
				while (!Stack.empty()) {
					const Value* Cur = Stack.pop_back_val();
					if (auto* GV = dyn_cast<GlobalVariable>(Cur)) {
						note(const_cast<GlobalVariable*>(GV));
						continue;
					}
					const auto* C = dyn_cast<Constant>(Cur);
					if (!C)
						continue;
					for (const Use& U : C->operands())
						if (U.get())
							Stack.push_back(U.get());
				}
			}
		}
	}
	if (Used.empty()) {
		if (ObfVerbose)
			errs() << "[indgv] " << F.getName() << ": no eligible globals\n";
		return PreservedAnalyses::all();
	}

	llvm::obf::Rng SelectRng = Ctx.R.fork("select");
	SmallVector<GlobalVariable*, 16> Chosen;
	for (GlobalVariable* GV : Used) {
		if (SelectRng.range(100) >= (uint32_t)Cfg.prob)
			continue;
		Chosen.push_back(GV);
		if (Cfg.maxSites && Chosen.size() >= Cfg.maxSites)
			break;
	}
	if (Chosen.empty())
		return PreservedAnalyses::all();

	SmallVector<Constant*, 16> Ptrs;
	DenseMap<GlobalVariable*, unsigned> SlotOf;
	for (GlobalVariable* GV : Chosen) {
		SlotOf[GV] = (unsigned)Ptrs.size();
		Ptrs.push_back(GV);
	}


	if (Cfg.moduleScope) {
		errs() << "[indgv] " << F.getName()
		       << ": scope=module is unsupported by the independent resolver; use scope=function\n";
		return PreservedAnalyses::all();
	}
	Function* Resolver = buildGlobalResolver(F, Chosen);
	if (!Resolver)
		return PreservedAnalyses::all();

	unsigned ConvertedGlobals = 0;
	for (GlobalVariable* GV : Chosen) {
		unsigned Slot = SlotOf.lookup(GV);
		bool Touched = false;

		// Snapshot uses. Rewriting replaces operands and may RAUW-delete a
		// constantexpr, so don't walk the use list live.
		SmallVector<Use*, 16> Uses;
		for (Use& U : GV->uses())
			Uses.push_back(&U);

		DenseMap<BasicBlock*, Value*> PredLoad;
		for (Use* UPtr : Uses) {
			User* Usr = UPtr->getUser();
			if (auto* PN = dyn_cast<PHINode>(Usr)) {
				if (PN->getFunction() != &F)
					continue;
				// Each incoming edge gets the decrypted address materialized in
				// its predecessor (PHI operands cannot be instructions defined
				// in the PHI's own block). EH-pad predecessors stay direct —
				// inserting there is illegal, and the raw address is equivalent.
				for (unsigned i = 0, e = PN->getNumIncomingValues(); i != e; ++i) {
					if (PN->getIncomingValue(i) != GV)
						continue;
					BasicBlock* Pred = PN->getIncomingBlock(i);
					if (!Pred || !llvm::obf::hasTerminatorCompat(*Pred))
						continue;
					Instruction* Term = Pred->getTerminator();
					if (Pred->isEHPad() || isa<CatchSwitchInst>(Term))
						continue;
					Value*& SlotV = PredLoad[Pred];
					if (!SlotV) {
						IRBuilder<> B(Term);
						SlotV = resolveGlobal(B, Resolver, Slot, "indgv.phi");
					}
					PN->setIncomingValue(i, SlotV);
					Touched = true;
				}
				continue;
			}

			auto* I = dyn_cast<Instruction>(Usr);
			if (!I) {
				// ConstantExpr (or another constant) user. Expand it at each
				// instruction that uses it inside this function.
				auto* CE = dyn_cast<ConstantExpr>(Usr);
				if (!CE)
					continue;
				SmallVector<Use*, 8> CEUses;
				for (Use& CU : CE->uses())
					CEUses.push_back(&CU);
				for (Use* CU : CEUses) {
					auto* UI = dyn_cast<Instruction>(CU->getUser());
					if (!UI || UI->getFunction() != &F)
						continue;
					if (auto* PN = dyn_cast<PHINode>(UI)) {
						for (unsigned i = 0, e = PN->getNumIncomingValues(); i != e; ++i) {
							if (PN->getIncomingValue(i) != CE)
								continue;
							BasicBlock* Pred = PN->getIncomingBlock(i);
							if (!Pred || !llvm::obf::hasTerminatorCompat(*Pred))
								continue;
							Instruction* Term = Pred->getTerminator();
							if (Pred->isEHPad() || isa<CatchSwitchInst>(Term))
								continue;
							IRBuilder<> B(Term);
							Value* Ptr = resolveGlobal(B, Resolver, Slot, "indgv.phi");
							Value* Mat = materialize(CE, B, GV, Ptr);
							if (!Mat || Mat == CE)
								continue;
							PN->setIncomingValue(i, Mat);
							Touched = true;
						}
						continue;
					}
					if (!useIsRewriteable(UI))
						continue;
					IRBuilder<> B(UI);
					Value* Ptr = resolveGlobal(B, Resolver, Slot, "indgv");
					Value* Mat = materialize(CE, B, GV, Ptr);
					if (!Mat || Mat == CE)
						continue;
					CU->set(Mat);
					Touched = true;
				}
				continue;
			}
			if (I->getFunction() != &F || !useIsRewriteable(I))
				continue;
			IRBuilder<> B(I);
			Value* Ptr = resolveGlobal(B, Resolver, Slot, "indgv");
			UPtr->set(Ptr);
			Touched = true;
		}

		if (Touched) {
			++ConvertedGlobals;
			++IndGvConverted;
		}
	}

	if (ObfVerbose)
		errs() << "[indgv] " << F.getName() << ": indirect " << ConvertedGlobals
		       << " global(s), resolver=function-local\n";

	// The private resolver is emitted only when at least one selected global exists.
	return PreservedAnalyses::none();
}
