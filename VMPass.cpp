// ============================================================================
// VMPass.cpp — Code Virtualisation pass : pass driver
//
// This file contains only:
//   - VMPassConfig::fromPassConfig() and validate()
//   - VMPass::run()
//
// The heavy lifting is split across:
//   VMPass_ISA.h            ISA enums, VMOpcodeMap, LCG constants
//   VMPass_Emitter.h/.cpp   BytecodeEmitter (two-pass IR -> bytecode compiler)
//   VMPass_Verifier.h/.cpp  verifyBytecode (post-emission sanity checker)
//   VMPass_Impl.h/.cpp      VMCtx, isVMEligible, VMImpl (IR transformation engine)
// ============================================================================

#include "llvm/ADT/Statistic.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/raw_ostream.h"

#include "llvm/Transforms/Obfuscator/VMPass.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Transforms/Obfuscator/VMPass_Impl.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include <limits>
#include <stdexcept>
#include <string>
#include <unordered_map>

using namespace llvm;

#define DEBUG_TYPE "vm"

// ============================================================================
// VMPassConfig
// ============================================================================

VMPassConfig VMPassConfig::fromPassConfig(const PassConfig& PC) {
	VMPassConfig Cfg;
	Cfg.enable = PC.enabled;

	std::unordered_map<std::string, std::string> Params;
	Params.reserve(PC.params.size());
	std::string ParseError;
	for (const auto &KV : PC.params) {
		std::string Key = StringRef(KV.first).lower();
		if (!Params.emplace(Key, KV.second).second)
			ParseError = "duplicate VM parameter after case normalization: " + Key;
	}
	auto getUInt = [&](StringRef Key, unsigned &Out) {
		auto It = Params.find(Key.str());
		if (It == Params.end() || !ParseError.empty())
			return;
		try {
			size_t Consumed = 0;
			unsigned long long Value = std::stoull(It->second, &Consumed, 10);
			if (Consumed != It->second.size() ||
			    Value > std::numeric_limits<unsigned>::max()) {
				ParseError = Key.str() + " must be an unsigned integer";
				return;
			}
			Out = static_cast<unsigned>(Value);
		} catch (const std::exception &) {
			ParseError = Key.str() + " must be an unsigned integer";
		}
	};
	auto getBool = [&](StringRef Key, bool &Out) {
		auto It = Params.find(Key.str());
		if (It == Params.end() || !ParseError.empty())
			return;
		StringRef Value(It->second);
		if (Value.equals_insensitive("1") || Value.equals_insensitive("true") ||
		    Value.equals_insensitive("yes") || Value.equals_insensitive("on")) {
			Out = true;
		} else if (Value.equals_insensitive("0") || Value.equals_insensitive("false") ||
		           Value.equals_insensitive("no") || Value.equals_insensitive("off")) {
			Out = false;
		} else {
			ParseError = Key.str() + " must be 0/1, true/false, yes/no or on/off";
		}
	};

	// Presets are applied before explicit options, so explicit values win.
	auto PresetIt = Params.find("preset");
	if (PresetIt != Params.end()) {
		std::string P = StringRef(PresetIt->second).lower();
		if (P == "light") {
			// Structural virtualisation only: keep the documented light bundle.
			Cfg.obfRegIdx = true;
			Cfg.encBytecode = true;
			Cfg.handlerVariants = 1;
			Cfg.encDispatch = false;
			Cfg.strongBytecode = false;
			Cfg.blindTargets = false;
			Cfg.hardened = false;
			Cfg.antiDebug = false;
		} else if (P == "medium") {
			Cfg.obfRegIdx = true;
			Cfg.encBytecode = true;
			Cfg.handlerVariants = 3;
			Cfg.encDispatch = true;
			Cfg.strongBytecode = true;
			Cfg.blindTargets = true;
		} else if (P == "high") {
			Cfg.obfRegIdx = true;
			Cfg.encBytecode = true;
			Cfg.handlerVariants = 3;
			Cfg.encDispatch = true;
			Cfg.strongBytecode = true;
			Cfg.blindTargets = true;
			Cfg.hardened = true;
			Cfg.threadedDispatch = true;
			Cfg.keyedDispatch = true;
		} else if (P == "max") {
			Cfg.obfRegIdx = true;
			Cfg.encBytecode = true;
			Cfg.handlerVariants = 4;
			Cfg.encDispatch = true;
			Cfg.strongBytecode = true;
			Cfg.blindTargets = true;
			Cfg.hardened = true;
			Cfg.threadedDispatch = true;
			Cfg.keyedDispatch = true;
			Cfg.lazyDecrypt = true;
			Cfg.constInStream = true;
			Cfg.nestedVM = true;
			Cfg.superOps = true;
			Cfg.rollingRegKey = true;
			Cfg.bindAntiDebug = true;
			Cfg.randISA = true;
			Cfg.perFnEngine = true;
			Cfg.metamorphicEngines = true;
			Cfg.handlerDecoys = 2; // applies to the plain engine; nested engine skips decoys
		} else {
			errs() << "[vm] unknown preset '" << PresetIt->second
			       << "'; using defaults plus explicit options\n";
		}
	}

	getUInt("minblocks", Cfg.minBlocks);
	getUInt("maxblocks", Cfg.maxBlocks);
	getBool("obfregidx", Cfg.obfRegIdx);
	getBool("encdispatch", Cfg.encDispatch);
	getBool("encbytecode", Cfg.encBytecode);
	getBool("constinstream", Cfg.constInStream);
	getBool("strongbytecode", Cfg.strongBytecode);
	getBool("blindtargets", Cfg.blindTargets);
	getBool("lazydecrypt", Cfg.lazyDecrypt);
	getBool("hardened", Cfg.hardened);
	getBool("regencrypt", Cfg.regEncrypt);
	getBool("rollingregkey", Cfg.rollingRegKey);
	getBool("antidebug", Cfg.antiDebug);
	getUInt("addispatchthreshold", Cfg.adDispatchThreshold);
	getUInt("adhandlerthreshold", Cfg.adHandlerThreshold);
	getUInt("addispatchinterval", Cfg.adDispatchInterval);
	getUInt("adhandlerprob", Cfg.adHandlerProb);
	getBool("bindantidebug", Cfg.bindAntiDebug);
	getUInt("handlervariants", Cfg.handlerVariants);
	getUInt("handlerdecoys", Cfg.handlerDecoys);
	getBool("nestedvm", Cfg.nestedVM);
	getUInt("nestedvmopcodes", Cfg.nestedVMOpcodes);
	getBool("nestedvmhardened", Cfg.nestedVMHardened);
	getBool("threadeddispatch", Cfg.threadedDispatch);
	getBool("keyeddispatch", Cfg.keyedDispatch);
	getBool("superops", Cfg.superOps);
	getBool("randisa", Cfg.randISA);
	getUInt("enginepoolsize", Cfg.enginePoolSize);
	getBool("metamorphicengines", Cfg.metamorphicEngines);
	getBool("perfnengine", Cfg.perFnEngine);

	if (!ParseError.empty()) {
		errs() << "[vm] invalid configuration: " << ParseError
		       << "; disabling pass\n";
		Cfg.enable = false;
		return Cfg;
	}

	// Explicitly report options whose prerequisites are not met instead of
	// silently pretending that their requested feature was enabled.
	if (!Cfg.encBytecode) {
		if (Cfg.lazyDecrypt && Params.count("lazydecrypt"))
			errs() << "[vm] lazyDecrypt requires encBytecode; disabling lazyDecrypt\n";
		if (Cfg.hardened && Params.count("hardened"))
			errs() << "[vm] hardened requires encBytecode; disabling hardened\n";
		if (Cfg.constInStream && Params.count("constinstream"))
			errs() << "[vm] constInStream requires encBytecode; disabling constInStream\n";
		if (Cfg.strongBytecode && Params.count("strongbytecode"))
			errs() << "[vm] strongBytecode requires encBytecode; disabling strongBytecode\n";
		Cfg.lazyDecrypt = false;
		Cfg.hardened = false;
		Cfg.constInStream = false;
		Cfg.strongBytecode = false;
	}
	if (Cfg.rollingRegKey && !Cfg.regEncrypt) {
		errs() << "[vm] rollingRegKey requires regEncrypt=1; disabling rollingRegKey\n";
		Cfg.rollingRegKey = false;
	}
	if (Cfg.nestedVMOpcodes > 0 && !Cfg.nestedVM) {
		errs() << "[vm] nestedVMOpcodes requires nestedVM=1; ignoring nestedVMOpcodes\n";
		Cfg.nestedVMOpcodes = 0;
	}
	if (Cfg.hardened) Cfg.regEncrypt = true;
	if (Cfg.threadedDispatch && Cfg.hardened)
		errs() << "[vm] threadedDispatch omits central-dispatch dead blocks and opaque predicate; wrapper/handler hardening remains active\n";

	if ((!Cfg.hardened || !Cfg.antiDebug) && Cfg.bindAntiDebug) {
		errs() << "[vm] bindAntiDebug requires hardened=1 and antiDebug=1; disabling bindAntiDebug\n";
		Cfg.bindAntiDebug = false;
	}
	if (Cfg.antiDebug && !Cfg.hardened && Params.count("antidebug"))
		errs() << "[vm] antiDebug requires hardened=1; antiDebug checks are inactive\n";
	if (Cfg.threadedDispatch && Cfg.hardened && Cfg.antiDebug &&
	    (Params.count("addispatchinterval") || Params.count("addispatchthreshold")))
		errs() << "[vm] threadedDispatch removes the central dispatch gate; "
		          "adDispatchInterval/adDispatchThreshold have no effect (handler checks remain)\n";

	// The dispatch mask is rounded to a power of two by the emitter. Bound the
	// input so the rounding loop cannot overflow and wrap to zero.
	if (Cfg.adDispatchInterval == 0) Cfg.adDispatchInterval = 64;
	if (Cfg.adDispatchInterval > (1u << 30)) {
		errs() << "[vm] adDispatchInterval exceeds 2^30; clamping to 2^30\n";
		Cfg.adDispatchInterval = (1u << 30);
	}
	if (Cfg.adHandlerProb > 100) {
		errs() << "[vm] adHandlerProb exceeds 100; clamping to 100\n";
		Cfg.adHandlerProb = 100;
	}
	if (Cfg.handlerVariants < 1) Cfg.handlerVariants = 1;
	if (Cfg.handlerVariants > kMaxHandlerVariants) Cfg.handlerVariants = kMaxHandlerVariants;
	if (Cfg.handlerDecoys > 3) Cfg.handlerDecoys = 3;
	if (Cfg.enginePoolSize < 1) Cfg.enginePoolSize = 1;
	if (Cfg.nestedVMHardened) {
		errs() << "[vm] nestedVMHardened is reserved and currently unsupported; disabling it\n";
		Cfg.nestedVMHardened = false;
	}
	if (Cfg.enginePoolSize < 2 && !Cfg.perFnEngine && Cfg.metamorphicEngines) {
		errs() << "[vm] metamorphicEngines requires enginePoolSize>=2 or perFnEngine=1; disabling it\n";
		Cfg.metamorphicEngines = false;
	}
	return Cfg;
}

bool VMPassConfig::validate() const {
	if (minBlocks < 1) return false;
	if (maxBlocks > 0 && maxBlocks < minBlocks) return false;
	return true;
}

// ============================================================================
// VMPass::run
// ============================================================================

PreservedAnalyses VMPass::run(Function& F, FunctionAnalysisManager& AM) {
	if (F.isDeclaration()) return PreservedAnalyses::all();

	VMCtx VCtx(F, AM);
	if (!VCtx.Cfg.enable) return PreservedAnalyses::all();

	{
		std::string Reason; raw_string_ostream RS(Reason);
		if (!isVMEligible(F, VCtx.FOC, VCtx.Cfg, &RS)) {
			LLVM_DEBUG(dbgs() << "[vm] skip '" << F.getName() << "': " << RS.str() << "\n");
			if (ObfVerbose) errs() << "[vm] skip '" << F.getName() << "': " << Reason << "\n";
			auto& MutFOC = *AM.getResult<FunctionObfContextAnalysis>(F);
			llvm::obf::recordObfPassSkip(MutFOC, "vm",
				Reason.empty() ? "ineligible" : Reason);
			return PreservedAnalyses::all();
		}
	}

	VMImpl Impl(VCtx);
	if (!Impl.run()) {
		LLVM_DEBUG(dbgs() << "[vm] fail '" << F.getName() << "': " << Impl.FailReason << "\n");
		if (ObfVerbose) {
			if (!Impl.FailReason.empty())
				errs() << "[vm] fail '" << F.getName() << "': " << Impl.FailReason << "\n";
			else
				errs() << "[vm] fail '" << F.getName() << "'" << "\n";
		}
		auto& MutFOC = *AM.getResult<FunctionObfContextAnalysis>(F);
		llvm::obf::recordObfPassSkip(MutFOC, "vm",
			Impl.FailReason.empty() ? "impl_failed" : Impl.FailReason);
		return PreservedAnalyses::all();
	}

	if (ObfVerbose)
		errs() << "[vm] virtualised '" << F.getName() << "' ["
		<< Impl.E.BC.size() << "B bytecode | "
		<< (unsigned)Impl.E.NVR << "vregs+"
		<< (unsigned)Impl.E.NVR64 << "vregs64+"
		<< (unsigned)Impl.E.NPR << "pregs"
		<< (VCtx.Cfg.obfRegIdx ? " |obf-idx" : "")
		<< (VCtx.Cfg.encBytecode ? " |enc-bc" : "")
		<< (VCtx.Cfg.hardened ? " |hardened" : "")
		<< "]\n";

	return PreservedAnalyses::none();
}