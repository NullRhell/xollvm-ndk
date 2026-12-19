#include "llvm/Transforms/Obfuscator/IndirectCall.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/EncryptedPtrTable.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include <cctype>
#include <string>

using namespace llvm;

#define DEBUG_TYPE "icall"

STATISTIC(ICallConverted, "Number of direct calls converted to indirect calls");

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
		return Name.starts_with("llvm.") || Name.starts_with("__obf_") ||
		       Name.starts_with("__strenc") || Name.starts_with("__decrypt") ||
		       Name.starts_with("__vcall") || Name.starts_with("__vm_") ||
		       Name.starts_with(".obf.") || Name.starts_with(".strenc");
	}

	// Direct call or invoke with a known, non-intrinsic callee. musttail is
	// skipped (indirect musttail is not reliable on AArch64). vararg is skipped:
	// the call type would have to forward the fixed args and the ellipsis, and
	// several targets reject an indirect vararg prototype. invoke is handled —
	// setCalledOperand keeps the normal and unwind edges, bundles, and conv.
	static bool isEligibleCall(CallBase* CB) {
		if (!CB || isa<CallBrInst>(CB))
			return false;
		if (!isa<CallInst>(CB) && !isa<InvokeInst>(CB))
			return false;
		if (CB->isInlineAsm())
			return false;
		if (CB->isMustTailCall())
			return false;
		Function* Callee = CB->getCalledFunction();
		if (!Callee)
			return false;
		if (Callee->isIntrinsic() || nameBlocked(Callee->getName()))
			return false;
		// A FunctionWrapper thunk is generated, but the user call site may
		// still be routed through icall. The wrapper's own body is excluded
		// because the pass skips generated functions at run() entry.
		if (llvm::obf::isObfGenerated(*Callee) &&
		    !Callee->getName().starts_with(".fw."))
			return false;
		if (Callee->isVarArg() || CB->getFunctionType()->isVarArg())
			return false;
		// EH pads can contain ordinary calls after the pad instruction; those
		// are fine. A call that *is* the pad cannot happen. Refuse token-typed
		// callees just in case.
		if (CB->getType()->isTokenTy())
			return false;
		return true;
	}

	// Build a per-function runtime resolver. Each call site supplies a compact
	// ID; the resolver selects the corresponding function address at runtime.
	// Optional cache slots are initialized lazily with atomic acquire/release
	// operations. Concurrent misses may store the same immutable target safely.
	static Function* buildRuntimeResolver(Function& Owner,
		ArrayRef<Function*> Callees, StringRef Name, bool UseCache) {
		if (Callees.empty())
			return nullptr;

		Module& M = *Owner.getParent();
		LLVMContext& C = M.getContext();
		Type* I32 = Type::getInt32Ty(C);
		Type* PtrTy = PointerType::getUnqual(C);
		FunctionType* FT = FunctionType::get(PtrTy, {I32}, false);
		Function* Resolver = Function::Create(
			FT, GlobalValue::PrivateLinkage, Name, M);
		Resolver->addFnAttr(Attribute::NoInline);
		Resolver->addFnAttr(Attribute::OptimizeNone);
		Resolver->addFnAttr(Attribute::NoUnwind);
		llvm::obf::markObfGenerated(*Resolver);

		BasicBlock* Entry = BasicBlock::Create(C, "entry", Resolver);
		BasicBlock* Invalid = BasicBlock::Create(C, "invalid", Resolver);
		BasicBlock* DispatchBlock = BasicBlock::Create(C, "dispatch", Resolver);
		Argument* Id = Resolver->getArg(0);
		Id->setName("callee.id");

		GlobalVariable* Cache = nullptr;
		Value* CacheSlot = nullptr;
		if (UseCache) {
			ArrayType* CacheTy = ArrayType::get(PtrTy, Callees.size());
			std::string CacheName = (Resolver->getName() + ".cache").str();
			Cache = new GlobalVariable(
				M, CacheTy, /*isConstant=*/false, GlobalValue::PrivateLinkage,
				ConstantAggregateZero::get(CacheTy), CacheName);
			Cache->setAlignment(M.getDataLayout().getPointerABIAlignment(0));
			Cache->setExternallyInitialized(true);

			BasicBlock* CacheLookup = BasicBlock::Create(C, "cache.lookup", Resolver);
			BasicBlock* CacheHit = BasicBlock::Create(C, "cache.hit", Resolver);
			IRBuilder<> EntryBuilder(Entry);
			Value* InRange = EntryBuilder.CreateICmpULT(
				Id, ConstantInt::get(cast<IntegerType>(I32), Callees.size()),
				"callee.id.valid");
			EntryBuilder.CreateCondBr(InRange, CacheLookup, Invalid);

			IRBuilder<> LookupBuilder(CacheLookup);
			CacheSlot = LookupBuilder.CreateInBoundsGEP(
				CacheTy, Cache,
				{ConstantInt::get(I32, 0), Id}, "cache.slot");
			LoadInst* Cached = LookupBuilder.CreateLoad(PtrTy, CacheSlot, "cache.value");
			Cached->setAtomic(AtomicOrdering::Acquire);
			Cached->setAlignment(M.getDataLayout().getPointerABIAlignment(0));
			Value* IsCached = LookupBuilder.CreateICmpNE(
				Cached, ConstantPointerNull::get(cast<PointerType>(PtrTy)),
				"cache.hit.test");
			LookupBuilder.CreateCondBr(IsCached, CacheHit, DispatchBlock);

			IRBuilder<> HitBuilder(CacheHit);
			HitBuilder.CreateRet(Cached);
		} else {
			IRBuilder<> EntryBuilder(Entry);
			EntryBuilder.CreateBr(DispatchBlock);
		}

		IRBuilder<> InvalidBuilder(Invalid);
		InvalidBuilder.CreateRet(ConstantPointerNull::get(cast<PointerType>(PtrTy)));

		IRBuilder<> DispatchBuilder(DispatchBlock);
		SwitchInst* Dispatch = DispatchBuilder.CreateSwitch(
			Id, Invalid, static_cast<unsigned>(Callees.size()));
		for (unsigned I = 0; I < Callees.size(); ++I) {
			BasicBlock* Case = BasicBlock::Create(
				C, "target." + std::to_string(I), Resolver);
			IRBuilder<> CaseBuilder(Case);
			if (UseCache) {
				StoreInst* Publish = CaseBuilder.CreateStore(Callees[I], CacheSlot);
				Publish->setAtomic(AtomicOrdering::Release);
				Publish->setAlignment(M.getDataLayout().getPointerABIAlignment(0));
			}
			CaseBuilder.CreateRet(Callees[I]);
			Dispatch->addCase(ConstantInt::get(cast<IntegerType>(I32), I), Case);
		}
		return Resolver;
	}

} // namespace

PreservedAnalyses IndirectCallPass::run(Function& F, FunctionAnalysisManager& AM) {
	if (F.isDeclaration() || llvm::obf::isObfGenerated(F))
		return PreservedAnalyses::all();

	llvm::obf::FuncPassCtx Ctx(F, AM, "icall");
	auto PC = Ctx.OC.getPassConfig("icall");
	if (!PC || !PC->enabled)
		return PreservedAnalyses::all();

	IndirectSiteConfig Cfg = IndirectSiteConfig::fromPassConfig(*PC, "icall");
	if (!Cfg.validate("icall")) {
		llvm::obf::recordObfPassSkip(*AM.getResult<FunctionObfContextAnalysis>(F),
			"icall", "invalid_config");
		return PreservedAnalyses::all();
	}
	if (!Cfg.enable || Cfg.prob <= 0)
		return PreservedAnalyses::all();

	// External declarations (libc, platform APIs, etc.) can be left as normal
	// imports for compatibility and transparent dependency inspection.
	bool IncludeExternal = true;
	if (PC->params.count("external")) {
		std::string ExternalMode = PC->params.at("external");
		for (char& Ch : ExternalMode)
			Ch = (char)std::tolower((unsigned char)Ch);
		if (ExternalMode == "skip" || ExternalMode == "0" || ExternalMode == "false")
			IncludeExternal = false;
		else if (ExternalMode != "include" && ExternalMode != "1" && ExternalMode != "true") {
			errs() << "[icall] " << F.getName()
			       << ": invalid external mode '" << ExternalMode
			       << "' (expected include or skip)\n";
			return PreservedAnalyses::all();
		}
	}

	llvm::obf::Rng SelectRng = Ctx.R.fork("select");

	SmallVector<CallBase*, 32> Sites;
	for (BasicBlock& BB : F) {
		for (Instruction& I : BB) {
			auto* CB = dyn_cast<CallBase>(&I);
			if (!isEligibleCall(CB))
				continue;
			if (!IncludeExternal && CB->getCalledFunction()->isDeclaration())
				continue;
			if (SelectRng.range(100) >= (uint32_t)Cfg.prob)
				continue;
			Sites.push_back(CB);
			if (Cfg.maxSites && Sites.size() >= Cfg.maxSites)
				break;
		}
		if (Cfg.maxSites && Sites.size() >= Cfg.maxSites)
			break;
	}
	if (Sites.empty()) {
		if (ObfVerbose)
			errs() << "[icall] " << F.getName() << ": no eligible calls\n";
		return PreservedAnalyses::all();
	}

	std::string Mode = "resolver";
	if (PC->params.count("mode"))
		Mode = PC->params.at("mode");
	for (char& Ch : Mode)
		Ch = (char)std::tolower((unsigned char)Ch);
	if (Mode == "resolver" && Cfg.moduleScope) {
		errs() << "[icall] " << F.getName()
		       << ": mode=resolver currently requires scope=function\n";
		return PreservedAnalyses::all();
	}
	if (Mode != "resolver" && Mode != "table") {
		errs() << "[icall] " << F.getName()
		       << ": invalid mode '" << Mode
		       << "' (expected resolver or table)\n";
		return PreservedAnalyses::all();
	}

	bool UseCache = true;
	if (PC->params.count("cache")) {
		std::string CacheValue = PC->params.at("cache");
		for (char& Ch : CacheValue)
			Ch = (char)std::tolower((unsigned char)Ch);
		if (CacheValue == "0" || CacheValue == "false" || CacheValue == "off")
			UseCache = false;
		else if (CacheValue == "1" || CacheValue == "true" || CacheValue == "on")
			UseCache = true;
		else {
			errs() << "[icall] " << F.getName()
			       << ": invalid cache value '" << CacheValue
			       << "' (expected 0/1, false/true, or off/on)\n";
			return PreservedAnalyses::all();
		}
	}

	unsigned Converted = 0;
	unsigned CalleeCount = 0;
	if (Mode == "resolver") {
		SmallVector<Function*, 32> Callees;
		DenseMap<Function*, unsigned> IdOf;
		for (CallBase* CB : Sites) {
			Function* Callee = CB->getCalledFunction();
			if (!Callee || IdOf.count(Callee))
				continue;
			unsigned Id = static_cast<unsigned>(Callees.size());
			Callees.push_back(Callee);
			IdOf[Callee] = Id;
		}
		std::string ResolverName = "__obf_icall_resolver_" + symSuffix(F);
		CalleeCount = static_cast<unsigned>(Callees.size());
		Function* Resolver = buildRuntimeResolver(F, Callees, ResolverName, UseCache);
		if (!Resolver)
			return PreservedAnalyses::all();

		for (CallBase* CB : Sites) {
			Function* Callee = CB->getCalledFunction();
			if (!Callee)
				continue;
			IRBuilder<> B(CB);
			Value* Id = ConstantInt::get(
				Type::getInt32Ty(F.getContext()), IdOf.lookup(Callee));
			Value* Ptr = B.CreateCall(Resolver->getFunctionType(), Resolver, {Id}, "icall.resolved");
			CB->setCalledOperand(Ptr);
			++Converted;
			++ICallConverted;
		}
	} else {
		DenseMap<Function*, unsigned> SlotOf;
		SmallVector<Constant*, 32> Ptrs;
		auto slotOf = [&](Function* Callee) -> unsigned {
			auto It = SlotOf.find(Callee);
			if (It != SlotOf.end())
				return It->second;
			unsigned Idx = (unsigned)Ptrs.size();
			Ptrs.push_back(Callee);
			SlotOf[Callee] = Idx;
			return Idx;
		};
		for (CallBase* CB : Sites)
			slotOf(CB->getCalledFunction());
		CalleeCount = static_cast<unsigned>(Ptrs.size());

		std::string Name = "icall." + symSuffix(F);
		uint64_t Key = Ctx.R.fork("key").u64();
		llvm::obf::EncryptedPtrTable Table;
		if (Cfg.moduleScope) {
			uint64_t ModKey = llvm::obf::mix64(Ctx.MasterSeed ^ llvm::obf::fnv1a64("icall.module"));
			Table = llvm::obf::EncryptedPtrTable::buildModuleTable(
				*F.getParent(), "icall", ModKey, Ptrs);
			if (Table.empty()) {
				if (ObfVerbose)
					errs() << "[icall] " << F.getName()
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
		Table.arm(F);
		for (CallBase* CB : Sites) {
			Function* Callee = CB->getCalledFunction();
			if (!Callee)
				continue;
			IRBuilder<> B(CB);
			Value* Ptr = Table.decrypt(B, slotOf(Callee), "icall");
			CB->setCalledOperand(Ptr);
			++Converted;
			++ICallConverted;
		}
	}

	if (ObfVerbose)
		errs() << "[icall] " << F.getName() << ": indirect " << Converted
		       << " call(s), " << CalleeCount << " callee(s), mode="
		       << Mode << ", cache=" << (Mode == "resolver" && UseCache ? "on" : "off") << "\n";

	return Converted ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
