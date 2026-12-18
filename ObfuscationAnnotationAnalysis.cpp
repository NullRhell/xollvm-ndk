#include "llvm/Transforms/Obfuscator/ObfuscationAnnotationAnalysis.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/Rng.h"
#include "llvm/Transforms/Obfuscator/Utils.h"
#include "llvm/Support/CommandLine.h"
#include <random>


using namespace llvm;
static cl::opt<std::string> ObfAll(
    "obf-all", cl::desc("Override annotations with this pass specification for every defined function"),
    cl::init(""));
AnalysisKey ObfuscationAnnotationAnalysis::Key;
uint64_t ObfuscationAnnotationCache::getFunctionSeed(const Function& F) const {
	// Stable across runs if ModuleSeed is stable.
	return llvm::obf::mix64(ModuleSeed ^ llvm::obf::fnv1a64(F.getName()) ^ 0x9E3779B97F4A7C15ull);
}
static uint64_t computeModuleSeed(const Module& M) {
	if (ObfSeed.getNumOccurrences() > 0)
		return ObfSeed;
	if (ObfDeterministic) {
		return llvm::obf::mix64(llvm::obf::fnv1a64(M.getModuleIdentifier()) ^ 0xD1B54A32D192ED03ull);
	}
	// Non-deterministic: OS entropy, mixed full-width so no draw's high bits
	// are discarded (the old shift-and-xor kept only ~16 bits of three draws).
	std::random_device rd;
	auto draw64 = [&] { return ((uint64_t)rd() << 32) | (uint64_t)rd(); };
	uint64_t s = llvm::obf::mix64(draw64());
	s = llvm::obf::mix64(s ^ draw64());
	return s;
}



// ============================================================================
// -obf-default / -obf-exclude / noobf
// ============================================================================

static std::string asObfSpec(StringRef Raw) {
	StringRef S = Raw.trim();
	if (S.empty())
		return {};
	if (S.starts_with_insensitive("obf")) {
		StringRef Rest = S.drop_front(3).ltrim();
		if (Rest.starts_with(":"))
			return S.str();
	}
	return ("obf: " + S).str();
}

// "none" as a pass token, or a bare noobf annotation, opts the function out
// of every global policy and of its own obf: passes.
static bool tokenIsNone(StringRef Tok) {
	Tok = Tok.trim();
	if (Tok.empty())
		return false;
	auto Paren = Tok.find('(');
	StringRef Name = Paren == StringRef::npos ? Tok : Tok.take_front(Paren).trim();
	return Name.equals_insensitive("none");
}

static bool annotationOptsOut(StringRef Raw) {
	StringRef S = Raw.trim();
	if (S.empty())
		return false;
	if (S.equals_insensitive("noobf"))
		return true;
	StringRef Spec = S;
	if (Spec.starts_with_insensitive("obf")) {
		StringRef Rest = Spec.drop_front(3).ltrim();
		if (!Rest.starts_with(":"))
			return false;
		Spec = Rest.drop_front(1).trim();
	}
	std::string Cur;
	int Depth = 0;
	auto flush = [&](StringRef Tok) {
		return tokenIsNone(Tok);
	};
	for (char C : Spec) {
		if (C == '(') {
			++Depth;
			Cur.push_back(C);
		} else if (C == ')') {
			if (Depth)
				--Depth;
			Cur.push_back(C);
		} else if (C == ',' && Depth == 0) {
			if (flush(Cur))
				return true;
			Cur.clear();
		} else {
			Cur.push_back(C);
		}
	}
	return flush(Cur);
}

static bool functionOptsOut(const Function& F) {
	for (const std::string& Ann : llvm::obf::readAnnotations(const_cast<Function*>(&F))) {
		if (annotationOptsOut(Ann))
			return true;
	}
	return false;
}

// Compiler and obfuscator helpers. These are never given a config, even when
// a global policy is on — obfuscating them breaks the passes that emitted them.
static bool isObfHelperOrCompilerFn(const Function& F) {
	if (F.isIntrinsic() || llvm::obf::isObfGenerated(F))
		return true;
	StringRef N = F.getName();
	return N.starts_with("llvm.") || N.starts_with("__obf_") ||
	       N.starts_with("__strenc") || N.starts_with("__decrypt") ||
	       N.starts_with("__vcall") || N.starts_with("__vm_") ||
	       N.starts_with("__cxx_global") || N.starts_with("_GLOBAL__") ||
	       N.starts_with(".obf.") || N.starts_with("adec.");
}

// -obf-exclude: comma-separated substrings of the linkage name.
static bool excludedByName(const Function& F) {
	if (ObfExclude.empty())
		return false;
	StringRef Name = F.getName();
	SmallVector<StringRef, 8> Parts;
	StringRef(ObfExclude).split(Parts, ',', /*MaxSplit=*/-1, /*KeepEmpty=*/false);
	for (StringRef Part : Parts) {
		Part = Part.trim();
		if (!Part.empty() && Name.contains(Part))
			return true;
	}
	return false;
}

// Overlay wins per pass: new passes are appended, and its params replace the
// base params of the same key. Explicit budget fields replace the default.
static ObfuscationConfig mergeOver(ObfuscationConfig Base, const ObfuscationConfig& Over) {
	for (const PassConfig& PC : Over.passes) {
		bool Found = false;
		for (PassConfig& Existing : Base.passes) {
			if (Existing.passName != PC.passName)
				continue;
			for (const auto& KV : PC.params)
				Existing.params[KV.first] = KV.second;
			if (!PC.rawInner.empty())
				Existing.rawInner = PC.rawInner;
			Existing.enabled = PC.enabled;
			Found = true;
			break;
		}
		if (!Found)
			Base.passes.push_back(PC);
	}
	if (Over.budgetMultiplier)
		Base.budgetMultiplier = Over.budgetMultiplier;
	if (Over.budgetHardCap)
		Base.budgetHardCap = Over.budgetHardCap;
	return Base;
}

ObfuscationAnnotationAnalysis::Result
ObfuscationAnnotationAnalysis::run(Module& M, ModuleAnalysisManager& MAM) {
	ObfuscationAnnotationCache Out;

	Out.ModuleSeed = computeModuleSeed(M);

	// Snapshot llvm.global.annotations initializer for content-based invalidation
	if (auto* GA = M.getGlobalVariable("llvm.global.annotations")) {
		Out.AnnotationsInit = GA->hasInitializer() ? GA->getInitializer() : nullptr;
	}
	else {
		Out.AnnotationsInit = nullptr;
	}

	// -obf-all replaces per-function annotations (historical). -obf-default
	// is the base layer an explicit obf: annotation merges on top of.
	// Size caps (-obf-max-function-insts / -blocks / -loop-depth) are enforced
	// by ObfuscationFunctionDriverPass once this config is attached, same as
	// an explicit annotation.
	ObfuscationConfig AllConfig;
	if (!ObfAll.empty())
		AllConfig = AnnotationParser::parseAnnotationString(asObfSpec(ObfAll.getValue()));

	ObfuscationConfig DefaultConfig;
	if (ObfAll.empty() && !ObfDefault.empty())
		DefaultConfig = AnnotationParser::parseAnnotationString(asObfSpec(ObfDefault.getValue()));

	if (ObfVerbose && !ObfDefault.empty())
		errs() << "[obf] -obf-default: " << ObfDefault << " ("
		       << DefaultConfig.passes.size() << " pass(es))\n";

	for (Function& F : M) {
		if (F.isDeclaration())
			continue;
		if (isObfHelperOrCompilerFn(F))
			continue;
		if (functionOptsOut(F)) {
			if (ObfVerbose)
				errs() << "[obf] " << F.getName()
				       << ": opted out (noobf / obf: none)\n";
			continue;
		}

		// Naked functions are not a safe place to inject a global policy
		// (the prologue the passes emit is not a naked prologue). An explicit
		// obf: annotation on a naked function is left untouched.
		bool Naked = F.hasFnAttribute(Attribute::Naked);
		ObfuscationConfig Cfg;
		if (!ObfAll.empty()) {
			if (Naked)
				continue;
			Cfg = AllConfig;
		} else if (!DefaultConfig.passes.empty() && !excludedByName(F) && !Naked) {
			Cfg = mergeOver(DefaultConfig, AnnotationParser::parseAnnotations(&F));
		} else {
			if (!DefaultConfig.passes.empty() && excludedByName(F) && ObfVerbose)
				errs() << "[obf] " << F.getName()
				       << ": -obf-exclude suppressed -obf-default\n";
			Cfg = AnnotationParser::parseAnnotations(&F);
		}
		if (!Cfg.passes.empty())
			Out.PerFunction[&F] = std::move(Cfg);
	}

	return Out;
}