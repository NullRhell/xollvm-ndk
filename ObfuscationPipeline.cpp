
#include "llvm/Transforms/Obfuscator/ObfuscationPipeline.h"
#include "llvm/Transforms/Obfuscator/AntiOptimizationShield.h"
#include "llvm/Transforms/Obfuscator/ArchaicWatermark.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/ObfVerify.h"
#include "llvm/Transforms/Obfuscator/AntiDecompiler.h"
#include "llvm/Transforms/Obfuscator/BogusControlFlow.h"
#include "llvm/Transforms/Obfuscator/Flattening.h"
#include "llvm/Transforms/Obfuscator/SplitBasicBlock.h"
#include "llvm/Transforms/Obfuscator/FunctionPartitioning.h"
#include "llvm/Transforms/Obfuscator/FunctionOutline.h"
#include "llvm/Transforms/Obfuscator/FuncOutline.h"
#include "llvm/Transforms/Obfuscator/BogusFuncs.h"
#include "llvm/Transforms/Obfuscator/CmpObf.h"
#include "llvm/Transforms/Obfuscator/VarSplit.h"
#include "llvm/Transforms/Obfuscator/StackObf.h"
#include "llvm/Transforms/Obfuscator/RodataSplit.h"
#include "llvm/Transforms/Obfuscator/ExportStub.h"
#include "llvm/Transforms/Obfuscator/Substitution.h"
#include "llvm/Transforms/Obfuscator/ShuffleOperations.h"
#include "llvm/Transforms/Obfuscator/StructAccess.h"
#include "llvm/Transforms/Obfuscator/AliasAccess.h"
#include "llvm/Transforms/Obfuscator/BasicBlockDuplication.h"
#include "llvm/Transforms/Obfuscator/MBAObfuscation.h"
#include "llvm/Transforms/Obfuscator/ConstantEncryption.h"
#include "llvm/Transforms/Obfuscator/SemanticDiffusion.h"
#include "llvm/Transforms/Obfuscator/StringEncryption.h"
#include "llvm/Transforms/Obfuscator/VirtualCall.h"
#include "llvm/Transforms/Obfuscator/FunctionWrapper.h"
#include "llvm/Transforms/Obfuscator/IndirectBranch.h"
#include "llvm/Transforms/Obfuscator/IndirectCall.h"
#include "llvm/Transforms/Obfuscator/IndirectGlobal.h"
#include "llvm/Transforms/Obfuscator/ObfRepairSSA.h"
#include "llvm/Transforms/Obfuscator/VMPass.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <unordered_set>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <functional>

using namespace llvm;

std::unordered_map<std::string, ObfuscationPipeline::PassOrderingRules>
ObfuscationPipeline::getOrderingRules() {
	std::unordered_map<std::string, PassOrderingRules> rules;

	// stub / exportstub extracts the real body before any other function
	// transform so later passes obfuscate the hidden implementation, while
	// icall on the stub can hide the forward call.
	rules["stub"] = PassOrderingRules{
		{},
		{"constenc", "mba", "substitution", "shuffle", "structaccess",
		 "aliasaccess", "split", "sdiff", "bbdup", "fpart", "foutline",
		 "outline", "bogusfuncs", "cmpobf", "varsplit", "stackobf",
		 "bcf", "flattening", "fw", "vcall", "icall", "indbr", "indgv",
		 "vm", "shield", "adec", "strenc", "rodatasplit", "watermark"},
		{}
	};

	// fmerge is module-only (like strenc) and actually runs first of all,
	// before the function pipeline (see ObfuscationModulePass in
	// Obfuscator.h) — this entry is display/meta-order only (obf-dump-config,
	// meta-order tests), placing it ahead of every function-level pass so the
	// merged super-functions get amplified by everything that follows.
	rules["fmerge"] = PassOrderingRules{
		{},  // before: nothing (runs first)
		{"mba","substitution","shuffle","structaccess","aliasaccess","split","sdiff","bbdup","bcf","vcall","icall","indbr","indgv","flattening","fw","shield","adec","strenc"},
		{}
	};

	// ConstEnc should run first (encrypts numeric constants before any
	// other pass rewrites the arithmetic around them).
	rules["constenc"] = PassOrderingRules{
		{},
		{"mba", "substitution", "shuffle", "structaccess", "aliasaccess", "split", "sdiff", "bbdup", "fw", "vcall", "icall", "indbr", "indgv", "bcf", "flattening", "shield"},
		{}
	};

	// MBA should run early (modifies arithmetic)
	rules["mba"] = PassOrderingRules{
		{},
		{"substitution", "split", "bcf", "flattening"},
		{}
	};

	// Substitution should run early
	rules["substitution"] = PassOrderingRules{
		{"mba"},
		{"split", "bcf", "flattening"},
		{}
	};

	// Shuffle only adjacent independent operations. Run after arithmetic
	// rewriting but before block/CFG transformations.
	rules["shuffle"] = PassOrderingRules{
		{"mba", "substitution"},
		{"split", "bcf", "flattening"},
		{}
	};

	// Struct field GEP lowering follows local instruction shuffling and runs
	// before block/CFG transformations. Only direct constant inbounds fields
	// in the default address space are eligible.
	rules["structaccess"] = PassOrderingRules{
		{"mba", "substitution", "shuffle"},
		{"split", "bcf", "flattening"},
		{}
	};

	// AliasAccess introduces local pointer-slot loads. Run after struct field
	// rewriting and local instruction shuffling, before CFG-heavy passes.
	rules["aliasaccess"] = PassOrderingRules{
		{"constenc", "mba", "substitution", "shuffle", "structaccess"},
		{"split", "bcf", "flattening"},
		{}
	};

	// Duplicate a tightly constrained pure block after block splitting but
	// before BCF/flattening rewrite the CFG and its predecessor structure.
	rules["bbdup"] = PassOrderingRules{
		{"constenc", "mba", "substitution", "shuffle", "structaccess",
		 "aliasaccess", "split", "sdiff"},
		{"bcf", "flattening", "fpart"},
		{}
	};



	// Virtual calls must run *after* flattening: vcall converts direct
	// calls to indirect, but flattening bails out on functions that
	// already contain indirect calls (Cfg.AllowIndirect=false by
	// default). Sequencing flattening first lets both passes coexist
	// in combo pipelines under strict-skip enforcement.
	rules["vcall"] = PassOrderingRules{
		{"mba", "split", "sdiff", "bcf", "flattening"},
		{},
		{}
	};

	// fw adds per-call-site forwarding chains. Run after function partitioning
	// and CFG flattening, before VM/call-indirection passes consume call sites.
	rules["fw"] = PassOrderingRules{
		{"fpart", "foutline", "flattening"},
		{"vm", "icall", "vcall", "shield", "adec"},
		{}
	};

	// Split should run before structural changes (vcall moved after flattening)
	rules["split"] = PassOrderingRules{
		{"mba", "substitution"},
		{"bcf", "flattening"},
		{}
	};

	// foutline extracts bounded, non-entry basic blocks after loop partitioning
	// but before CFG flattening and call/branch indirection.
	rules["foutline"] = PassOrderingRules{
		{"bbdup", "fpart"},
		{"fw", "bcf", "flattening", "vcall", "icall", "indbr", "indgv",
		 "vm", "shield", "adec"},
		{}
	};

	// outline extracts eligible blocks into .obf.out helpers after stub so
	// exported .obf.impl bodies can be outlined, and before mba/bcf/flattening
	// and call/branch indirection so later passes see the new call edges.
	rules["outline"] = PassOrderingRules{
		{"stub"},
		{"bogusfuncs", "mba", "bcf", "flattening", "icall", "indbr", "indgv",
		 "fw", "vcall", "vm", "shield", "adec", "watermark"},
		{}
	};

	// bogusfuncs plants decoy helpers after outline so the generated
	// .obf.aux names sit next to .obf.out micro-functions, then lets icall
	// and the CFG passes observe the anchored dead calls.
	rules["bogusfuncs"] = PassOrderingRules{
		{"stub", "outline"},
		{"mba", "bcf", "flattening", "icall", "indbr", "indgv",
		 "fw", "vcall", "vm", "shield", "adec", "watermark"},
		{}
	};

	// cmpobf rewrites integer compares before MBA/flattening consume them.
	rules["cmpobf"] = PassOrderingRules{
		{"stub", "outline", "bogusfuncs"},
		{"mba", "substitution", "bcf", "flattening", "icall", "indbr",
		 "vm", "shield", "adec", "watermark"},
		{}
	};

	// varsplit encodes local integer allocas before aliasaccess/flattening
	// rewrite stack slots.
	rules["varsplit"] = PassOrderingRules{
		{"stub", "outline"},
		{"aliasaccess", "stackobf", "flattening", "shield", "adec", "watermark"},
		{}
	};

	// stackobf rebuilds the stack frame after local/CFG preparation so the
	// scattered arena and dynamic SP shift survive later hardening.
	rules["stackobf"] = PassOrderingRules{
		{"stub", "outline", "varsplit", "aliasaccess", "bcf", "flattening"},
		{"shield", "adec", "watermark"},
		{}
	};

	// fpart extracts a natural loop while the original loop structure exists.
	// It runs after local arithmetic/CFG preparation and before passes that
	// replace the structured CFG with dispatchers or indirect branches.
	rules["fpart"] = PassOrderingRules{
		{"mba", "substitution", "split", "sdiff", "bbdup"},
		{"foutline", "bcf", "flattening", "vcall", "icall", "indbr", "indgv", "vm", "shield", "adec"},
		{}
	};

	// Semantic diffusion should happen before CFG-heavy passes.
	rules["sdiff"] = PassOrderingRules{
		{"mba", "substitution", "split"},
		{"bbdup", "bcf", "flattening"},
		{}
	};

	// BCF can run independently but better before flattening
	rules["bcf"] = PassOrderingRules{
		{"mba", "substitution", "split", "sdiff", "bbdup"},
		{"flattening"},
		{}
	};

	// Flattening should run before anti-decompiler. vcall / icall / indbr must
	// follow flattening so the flattener still sees direct branches and calls.
	// vm is a real conflict (both rewrite the whole CFG). Listing it here, on
	// the alphabetically earlier name, is what makes enforceConflicts fire:
	// the check only reports when the pass that owns the conflict list sorts
	// before the other name.
	rules["flattening"] = PassOrderingRules{
		{"mba", "substitution", "split","sdiff", "bbdup", "bcf"},
		{"vcall", "icall", "indbr", "indgv", "adec"},
		{"vm"}
	};

	// Shield runs after all obfuscation but before adec.
	rules["shield"] = PassOrderingRules{
		{"mba", "substitution", "split", "sdiff", "bbdup", "bcf", "vcall", "icall", "indbr", "indgv", "flattening"},
		{"adec"},
		{}
	};

	// strenc is a module-only pass (StringEncryptionPass runs before the
	// function pipeline). The ordering below only affects display in
	// obf-dump-config and the meta-order tests — place it after all
	// CFG/IR-mutating passes and before adec to match real-world intent:
	// encrypt strings on already-obfuscated code, before final anti-decompiler.
	rules["strenc"] = PassOrderingRules{
		{"mba", "substitution", "split", "sdiff", "bcf", "vcall", "icall", "indbr", "indgv", "flattening", "shield"},
		{"adec", "rodatasplit"},
		{}
	};

	// rodatasplit is module-only and runs after strenc so C strings stay
	// owned by the string encryptor.
	rules["rodatasplit"] = PassOrderingRules{
		{"strenc"},
		{"adec"},
		{}
	};

	// Anti-decompiler runs after shield; watermark is planted last so the
	// plaintext string reference stays visible in the final function body.
	rules["adec"] = PassOrderingRules{
		{"mba", "substitution", "split", "sdiff", "bcf", "vcall", "icall", "indbr", "indgv", "flattening", "shield", "strenc"},
		{"watermark"},
		{}
	};

	// Per-function watermark anchors a plaintext .rodata string in the
	// annotated function. Run after CFG/VM/indirection/shield/adec so those
	// passes cannot hide or rewrite the direct reference.
	rules["watermark"] = PassOrderingRules{
		{"constenc", "mba", "substitution", "shuffle", "structaccess",
		 "aliasaccess", "split", "sdiff", "bbdup", "fpart", "foutline",
		 "outline", "bogusfuncs", "fw",
		 "bcf", "flattening", "vcall", "icall", "indbr", "indgv", "vm",
		 "shield", "adec", "strenc", "stub", "stackobf"},
		{},
		{}
	};

	// indbr rewrites direct branches into indirectbr after CFG passes have
	// run (flattening bails out on indirectbr; bcf/split should see the
	// original edges). It conflicts with vm: vm rejects functions that
	// already contain indirectbr, and it deletes the CFG indbr would hide.
	rules["indbr"] = PassOrderingRules{
		{"mba", "substitution", "split", "sdiff", "bcf", "flattening"},
		{"icall", "vcall", "indgv", "shield", "adec"},
		{"vm"}
	};

	// icall hides direct callees. vm (and flattening) must run first, while
	// calls are still direct — same reason vcall is sequenced here.
	rules["icall"] = PassOrderingRules{
		{"mba", "substitution", "split", "sdiff", "bcf", "flattening", "vm", "indbr"},
		{"vcall", "shield", "adec"},
		{}
	};

	// indgv runs after CFG shaping and before vm, so the virtualizer sees
	// indirect global addresses rather than embedding raw pointers. It does
	// not conflict with vm.
	rules["indgv"] = PassOrderingRules{
		{"mba", "substitution", "split", "sdiff", "bcf", "flattening", "indbr"},
		{"vm", "shield", "adec"},
		{}
	};

	rules["vm"] = PassOrderingRules{
		// vm rewrites the function body into a bytecode interpreter and
		// builds a static callee table. It must run *before* vcall/icall —
		// after those the call sites have indirect (runtime) callees,
		// which vm cannot emit into its constant CalleeTab. indgv runs
		// first so global addresses are already indirect.
		/*before=*/ {"mba", "substitution", "split", "sdiff", "bcf", "indgv"},
		/*after=*/  {"vcall", "icall", "shield", "adec"},
		/*conflicts=*/ {"flattening", "indbr"},
    };

	return rules;
}

static bool containsPass(const std::vector<std::string>& sortedUnique,
	const std::string& p) {
	return std::binary_search(sortedUnique.begin(), sortedUnique.end(), p);
}

std::vector<std::string> ObfuscationPipeline::topologicalSort(
	const std::vector<std::string>& passes,
	const std::unordered_map<std::string, PassOrderingRules>& rules) {

	std::vector<std::string> nodes = passes;
	std::sort(nodes.begin(), nodes.end());
	nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());

	std::map<std::string, std::set<std::string>> adj;
	std::map<std::string, unsigned> indeg;

	for (const auto& n : nodes) {
		adj[n];
		indeg[n] = 0;
	}

	auto addEdge = [&](const std::string& u, const std::string& v) {
		if (u == v)
			return;
		if (!containsPass(nodes, u) || !containsPass(nodes, v))
			return;

		// IMPORTANT: only increment indegree if edge is new
		if (adj[u].insert(v).second) {
			indeg[v]++;
		}
		};

	for (const auto& p : nodes) {
		auto it = rules.find(p);
		if (it == rules.end())
			continue;

		const PassOrderingRules& r = it->second;

		// before: b runs before p  =>  edge b -> p
		for (const auto& b : r.before)
			addEdge(b, p);

		// after: a runs after p   =>  edge p -> a
		for (const auto& a : r.after)
			addEdge(p, a);
	}

	std::set<std::string> ready;
	for (const auto& n : nodes) {
		if (indeg[n] == 0)
			ready.insert(n);
	}

	std::vector<std::string> out;
	out.reserve(nodes.size());

	while (!ready.empty()) {
		std::string u = *ready.begin();
		ready.erase(ready.begin());
		out.push_back(u);

		for (const auto& v : adj[u]) {
			auto& d = indeg[v];
			if (d > 0)
				--d;
			if (d == 0)
				ready.insert(v);
		}
	}

	if (out.size() != nodes.size()) {
		std::set<std::string> seen(out.begin(), out.end());
		std::string CycleMembers;
		for (const auto& n : nodes) {
			if (seen.count(n))
				continue;
			if (!CycleMembers.empty())
				CycleMembers += ", ";
			CycleMembers += n;
		}
		report_fatal_error(
			Twine("obfuscator: dependency cycle in pass ordering involving: ") +
			CycleMembers,
			/*gen_crash_diag=*/false);
	}

	return out;
}

std::vector<std::string> ObfuscationPipeline::getRecommendedOrder(
	const std::vector<std::string>& requestedPasses) {

	auto rules = getOrderingRules();
	return topologicalSort(requestedPasses, rules);
}

void ObfuscationPipeline::enforceConflicts(
	const std::vector<std::string>& passes,
	const std::unordered_map<std::string, PassOrderingRules>& rules) {

	std::unordered_set<std::string> enabled(passes.begin(), passes.end());
	for (const auto& p : enabled) {
		auto it = rules.find(p);
		if (it == rules.end())
			continue;
		for (const auto& c : it->second.conflicts) {
			if (!enabled.count(c))
				continue;
			// Stable ordering for the error message (avoids duplicate fatal
			// from the symmetric pair).
			if (p < c) {
				report_fatal_error(
					Twine("obfuscator: conflicting passes both enabled: '")
					+ p + "' and '" + c + "'",
					/*gen_crash_diag=*/false);
			}
		}
	}
}

void ObfuscationPipeline::validateExplicitOrder(
	std::vector<std::string>& cliOrder,
	const std::unordered_map<std::string, PassOrderingRules>& rules) {

	std::unordered_set<std::string> seen;
	std::vector<std::string> deduped;
	deduped.reserve(cliOrder.size());

	for (const auto& name : cliOrder) {
		if (rules.find(name) == rules.end()) {
			report_fatal_error(
				Twine("obfuscator: -obf-pipeline-ordering: unknown pass name '")
				+ name + "'",
				/*gen_crash_diag=*/false);
		}
		if (seen.insert(name).second)
			deduped.push_back(name);
	}
	cliOrder = std::move(deduped);
}

std::vector<std::string> ObfuscationPipeline::getPassOrder(
	const std::vector<std::string>& enabledPasses) {

	auto rules = getOrderingRules();

	// Conflict check covers both BUG-06 (topo path) and CLI override path:
	// if two mutually exclusive passes are enabled together, fail loud
	// regardless of which ordering mode is active.
	enforceConflicts(enabledPasses, rules);

	// Priority 1: explicit CLI order.
	std::string cliRaw = std::string(ObfPipelineOrdering);
	if (!cliRaw.empty()) {
		std::vector<std::string> cli = ParsePipelineOrdering(cliRaw);
		validateExplicitOrder(cli, rules);

		std::unordered_set<std::string> enabledSet(
			enabledPasses.begin(), enabledPasses.end());

		std::vector<std::string> result;
		result.reserve(enabledPasses.size());
		std::unordered_set<std::string> placed;

		// Emit CLI-listed passes that are actually enabled, in CLI order.
		for (const auto& name : cli) {
			if (enabledSet.count(name) && placed.insert(name).second)
				result.push_back(name);
			else if (!enabledSet.count(name) && ObfVerbose)
				errs() << "obfuscator: CLI-ordered pass '" << name
				       << "' not enabled for this function; skipping\n";
		}

		// Append remaining enabled passes in topo order so partial CLI lists
		// still get a sensible tail.
		std::vector<std::string> remaining;
		remaining.reserve(enabledPasses.size());
		for (const auto& name : enabledPasses)
			if (!placed.count(name))
				remaining.push_back(name);

		auto tail = topologicalSort(remaining, rules);
		for (const auto& name : tail)
			result.push_back(name);

		return result;
	}

	// Priority 2: per-annotation order verbatim.
	if (ObfPipelineOrderingAnn)
		return enabledPasses;

	// Priority 3: topological sort (default).
	return topologicalSort(enabledPasses, rules);
}

void ObfuscationPipeline::buildPipeline(FunctionPassManager& FPM,
	const ObfuscationConfig& config) {

	auto enabledPasses = config.getEnabledPasses();

	if (enabledPasses.empty()) {
		return;
	}

	auto orderedPasses = getPassOrder(enabledPasses);



	if (ObfVerbose)
	{
		errs() << "Building obfuscation pipeline: ";
		for (const auto& pass : orderedPasses)
			errs() << pass << " ";
		errs() << "\n";
	}

	auto add = [&](auto Pass, llvm::StringRef Label, bool RepairSSA)
		{
			FPM.addPass(std::move(Pass));
			if (RepairSSA)
				FPM.addPass(llvm::obf::ObfRepairSSAFunctionPass(Label));
			if (ObfVerify)
				FPM.addPass(llvm::obf::ObfVerifyFunctionPass(Label));
		};

	if (ObfVerify)
		FPM.addPass(llvm::obf::ObfVerifyFunctionPass("pre"));

	// Add passes in order
	for (const auto& passName : orderedPasses) {
		if (passName == "strenc") {
			continue; // module pass only
		}

		if (passName == "fmerge") {
			continue; // module pass only
		}

		if (passName == "rodatasplit") {
			continue; // module pass only
		}

		if (passName == "stub") {
			add(ExportStubPass(), passName, false);
		}
		else if (passName == "constenc") {
			add(ConstEncPass(), passName, false);
		}
		else if (passName == "mba") {
			add(MBAPass(), passName, false);
		}
		else if (passName == "substitution") {
			add(SubstitutionPass(), passName, false);
		}
		else if (passName == "shuffle") {
			add(ShuffleOperationsPass(), passName, false);
		}
		else if (passName == "structaccess") {
			add(StructAccessPass(), passName, false);
		}
		else if (passName == "aliasaccess") {
			add(AliasAccessPass(), passName, false);
		}
		else if (passName == "bbdup") {
			add(BasicBlockDuplicationPass(), passName, false);
		}
		else if (passName == "fw") {
			add(FunctionWrapperPass(), passName, false);
		}
		else if (passName == "vcall") {
			add(VirtualCallPass(), passName, false);
		}
		else if (passName == "indbr") {
			add(IndirectBranchPass(), passName, false);
		}
		else if (passName == "icall") {
			add(IndirectCallPass(), passName, false);
		}
		else if (passName == "indgv") {
			add(IndirectGlobalPass(), passName, false);
		}
		else if (passName == "split") {
			add(SplitBasicBlockPass(), passName, false);
		}
		else if (passName == "fpart") {
			add(FunctionPartitioningPass(), passName, false);
		}
		else if (passName == "foutline") {
			add(FunctionOutlinePass(), passName, false);
		}
		else if (passName == "outline") {
			add(FuncOutlinePass(), passName, false);
		}
		else if (passName == "bogusfuncs") {
			add(BogusFuncsPass(), passName, false);
		}
		else if (passName == "cmpobf") {
			add(CmpObfPass(), passName, false);
		}
		else if (passName == "varsplit") {
			add(VarSplitPass(), passName, false);
		}
		else if (passName == "stackobf") {
			add(StackObfPass(), passName, false);
		}
		else if (passName == "sdiff")
		{
			add(SemanticDiffusionPass(), passName, false);
		}
		else if (passName == "bcf") {
			add(BogusControlFlowPass(), passName, false);
		}
		else if (passName == "flattening") {
			add(FlatteningPass(), passName, false);
		}
		else if (passName == "adec") {
			add(AntiDecompilerPass(), passName, false);
		}
		else if (passName == "shield") {
			add(AntiOptimizationShieldPass(), passName, false);	
		}
		else if (passName == "vm") {
			// vm restructures the CFG aggressively (rewrites the function
			// body into a bytecode interpreter loop); matches NeedsSSARepair
			// = true for "vm" in getPassEntries() below.
			add(VMPass(), passName, true);
		}
		else if (passName == "watermark") {
			add(FunctionWatermarkPass(), passName, false);
		}
	}

	if (ObfVerify)
		FPM.addPass(llvm::obf::ObfVerifyFunctionPass("final"));
}



std::vector<ObfPassEntry> ObfuscationPipeline::getPassEntries(
	const ObfuscationConfig& config) {

	auto enabledPasses = config.getEnabledPasses();
	if (enabledPasses.empty())
		return {};

	auto orderedPasses = getPassOrder(enabledPasses);

	std::vector<ObfPassEntry> Entries;
	Entries.reserve(orderedPasses.size());

	for (const auto& passName : orderedPasses) {
		if (passName == "strenc")
			continue; // module pass only

		if (passName == "fmerge")
			continue; // module pass only

		if (passName == "rodatasplit")
			continue; // module pass only

		ObfPassEntry E;
		E.Name = passName;
		E.NeedsSSARepair = false;

		if (passName == "stub") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return ExportStubPass().run(F, AM);
				};
		}
		else if (passName == "constenc") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return ConstEncPass().run(F, AM);
				};
		}
		else if (passName == "mba") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return MBAPass().run(F, AM);
				};
		}
		else if (passName == "substitution") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return SubstitutionPass().run(F, AM);
				};
		}
		else if (passName == "shuffle") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return ShuffleOperationsPass().run(F, AM);
				};
		}
		else if (passName == "structaccess") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return StructAccessPass().run(F, AM);
				};
		}
		else if (passName == "aliasaccess") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return AliasAccessPass().run(F, AM);
			};
		}
		else if (passName == "bbdup") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return BasicBlockDuplicationPass().run(F, AM);
			};
		}
		else if (passName == "fw") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return FunctionWrapperPass().run(F, AM);
			};
		}
		else if (passName == "vcall") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return VirtualCallPass().run(F, AM);
				};
		}
		else if (passName == "indbr") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return IndirectBranchPass().run(F, AM);
				};
		}
		else if (passName == "icall") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return IndirectCallPass().run(F, AM);
				};
		}
		else if (passName == "indgv") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return IndirectGlobalPass().run(F, AM);
				};
		}
		else if (passName == "split") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return SplitBasicBlockPass().run(F, AM);
				};
		}
		else if (passName == "fpart") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return FunctionPartitioningPass().run(F, AM);
				};
		}
		else if (passName == "foutline") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return FunctionOutlinePass().run(F, AM);
				};
		}
		else if (passName == "outline") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return FuncOutlinePass().run(F, AM);
				};
		}
		else if (passName == "bogusfuncs") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return BogusFuncsPass().run(F, AM);
				};
		}
		else if (passName == "cmpobf") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return CmpObfPass().run(F, AM);
				};
		}
		else if (passName == "varsplit") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return VarSplitPass().run(F, AM);
				};
		}
		else if (passName == "stackobf") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return StackObfPass().run(F, AM);
				};
		}
		else if (passName == "sdiff") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return SemanticDiffusionPass().run(F, AM);
				};
		}
		else if (passName == "bcf") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return BogusControlFlowPass().run(F, AM);
				};
		}
		else if (passName == "flattening") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return FlatteningPass().run(F, AM);
				};
		}
		else if (passName == "adec") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return AntiDecompilerPass().run(F, AM);
				};
		}
		else if (passName == "shield") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return AntiOptimizationShieldPass().run(F, AM);
				};
		}
		else if (passName == "vm") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return VMPass().run(F, AM);
				};
			E.NeedsSSARepair = true;   // restructures CFG aggressively
		}
		else if (passName == "watermark") {
			E.Run = [](Function& F, FunctionAnalysisManager& AM) {
				return FunctionWatermarkPass().run(F, AM);
				};
		}
		else {
			continue; // unknown pass, skip
		}

		Entries.push_back(std::move(E));
	}

	return Entries;
}