#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/Utils.h"


#include "llvm/Transforms/Obfuscator/PassIds.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"

#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Function.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <regex>
#include <stdexcept>
#include <cctype>
#include <initializer_list>
#include <limits>

using namespace llvm;

// ============================================================================
// ObfuscationConfig 
// ============================================================================

std::optional<PassConfig> ObfuscationConfig::getPassConfig(std::string_view passName) const {
	auto it =
		std::find_if(passes.begin(), passes.end(), [&](const PassConfig& pc) {
		return pc.enabled && pc.passName == passName;
			});

	return (it != passes.end()) ? std::optional<PassConfig>(*it) : std::nullopt;
}

bool ObfuscationConfig::isPassEnabled(const std::string& passName) const {
	return getPassConfig(passName).has_value();
}

std::vector<std::string> ObfuscationConfig::getEnabledPasses() const {
	std::vector<std::string> result;
	for (const auto& pc : passes) {
		if (pc.enabled) {
			result.push_back(pc.passName);
		}
	}
	return result;
}

// ============================================================================
// AnnotationParser 
// ============================================================================

std::string AnnotationParser::extractObfuscationSpec(const std::string& annotation) {
	// Handle "obf:" prefix (case-insensitive: "OBF:", "Obf :", ...).
	std::regex obfPrefixRe(R"(obf\s*:\s*(.+))", std::regex::icase);
	std::smatch m;

	if (std::regex_search(annotation, m, obfPrefixRe)) {
		return m[1].str();
	}

	// No prefix, return as-is
	return annotation;
}

std::unordered_map<std::string, std::string>
AnnotationParser::parseParams(const std::string& paramStr)
{

	std::unordered_map<std::string, std::string> params;

	if (paramStr.empty()) {
		return params;
	}

	std::regex paramRe(R"((\w+)\s*=\s*(?:\"([^\"]*)\"|([^\s,]+)))");

	auto begin = std::sregex_iterator(paramStr.begin(), paramStr.end(), paramRe);
	auto end = std::sregex_iterator();

	for (std::sregex_iterator i = begin; i != end; ++i) {
		std::smatch match = *i;
		std::string key = match[1].str();
		std::string value = match[2].matched ? match[2].str() : match[3].str();

		params[key] = value;
	}

	return params;
}

PassConfig AnnotationParser::parsePassConfig(const std::string& passSpec) {
	PassConfig config;
	std::string spec = passSpec;
	// trim...

	// Find the first '(' � everything before is the pass name
	auto parenPos = spec.find('(');
	if (parenPos == std::string::npos) {
		// No params: just a name
		config.passName = llvm::obf::normalizePassId(
			StringRef(spec).trim().lower());
		config.enabled = true;
		return config;
	}

	config.passName = llvm::obf::normalizePassId(
		StringRef(spec.substr(0, parenPos)).trim().lower());

	// Extract content between outermost parens (handles nesting)
	int depth = 0;
	size_t start = std::string::npos, end = std::string::npos;
	for (size_t i = parenPos; i < spec.size(); i++) {
		if (spec[i] == '(') {
			if (depth++ == 0) start = i + 1;
		}
		else if (spec[i] == ')') {
			if (--depth == 0) { end = i; break; }
		}
	}

	if (start != std::string::npos && end != std::string::npos) {
		config.params = parseParams(spec.substr(start, end - start));
		// For strenc_stub: the inner content is sub-pass specs, not key=val pairs.
		// Store the raw inner string for later re-parsing.
		config.rawInner = spec.substr(start, end - start);
	}

	config.enabled = true;
	return config;
}

bool AnnotationParser::validatePassConfig(const PassConfig& config) {
	// Known passes
	if (!llvm::obf::isKnownCanonicalPassId(config.passName)) {
		errs() << "Warning: Unknown obfuscation pass: " << config.passName << "\n";
		return false;
	}
	return true;
}

ObfuscationConfig AnnotationParser::parseAnnotationString(
	const std::string& annotation) {

	ObfuscationConfig config;

	// Extract the obfuscation specification
	std::string spec = extractObfuscationSpec(annotation);
	StringRef specRef = StringRef(spec).trim();

	// "obf:" / "obf: " with nothing after it is an empty spec, not a pass
	// named "obf:". annotate("obf: ") is how tests spell "no explicit passes".
	if (specRef.empty() || specRef.equals_insensitive("obf:"))
		return config;
	if (specRef.starts_with_insensitive("obf")) {
		StringRef rest = specRef.drop_front(3).ltrim();
		if (rest == ":" || (rest.starts_with(":") && rest.drop_front(1).trim().empty()))
			return config;
	}

	spec = specRef.str();

	// Split by comma (but not commas inside parentheses)
	std::vector<std::string> passSpecs;
	std::string current;
	int parenDepth = 0;

	for (char c : spec) {
		if (c == '(') {
			parenDepth++;
			current += c;
		}
		else if (c == ')') {
			parenDepth--;
			current += c;
		}
		else if (c == ',' && parenDepth == 0) {
			if (!current.empty()) {
				passSpecs.push_back(current);
				current.clear();
			}
		}
		else {
			current += c;
		}
	}

	if (!current.empty()) {
		passSpecs.push_back(current);
	}

	auto parseBudgetUInt = [](StringRef Raw, unsigned& Out) -> bool {
		Raw = Raw.trim();
		if (Raw.empty())
			return false;
		unsigned long long V = 0;
		if (Raw.getAsInteger(10, V))
			return false;
		if (V > std::numeric_limits<unsigned>::max())
			return false;
		Out = static_cast<unsigned>(V);
		return true;
	};

	auto applyBudgetKey = [&](StringRef Key, StringRef Val) -> bool {
		std::string K = Key.trim().lower();
		unsigned N = 0;
		if (K == "budget" || K == "budgetmultiplier") {
			if (!parseBudgetUInt(Val, N)) {
				errs() << "Error parsing budget parameters: invalid value '"
				       << Val.trim() << "'\n";
				return true;
			}
			config.budgetMultiplier = N;
			return true;
		}
		if (K == "budgetmax") {
			if (!parseBudgetUInt(Val, N)) {
				errs() << "Error parsing budget parameters: invalid value '"
				       << Val.trim() << "'\n";
				return true;
			}
			config.budgetHardCap = N;
			return true;
		}
		return false;
	};

	// Parse each pass specification. Standalone budget tokens
	// (`budget=40`, `budgetMax=50000`, `budgetMultiplier=40`) are accepted
	// here so the documented annotation syntax actually takes effect.
	for (const auto& passSpec : passSpecs) {
		StringRef Spec = StringRef(passSpec).trim();
		if (Spec.equals_insensitive("none") || Spec.equals_insensitive("noobf"))
			continue;
		auto Eq = Spec.find('=');
		if (Eq != StringRef::npos && Spec.find('(') == StringRef::npos) {
			if (applyBudgetKey(Spec.take_front(Eq), Spec.drop_front(Eq + 1)))
				continue;
		}

		PassConfig pc = parsePassConfig(passSpec);
		if (pc.enabled && validatePassConfig(pc)) {
			config.passes.push_back(pc);
		}
	}

	// Nested budget params on any pass token, e.g. mba(budget=40).
	// Last occurrence wins, matching annotation merge semantics.
	for (const auto& pc : config.passes) {
		for (const auto& KV : pc.params)
			applyBudgetKey(KV.first, KV.second);
	}

	return config;
}


ObfuscationConfig AnnotationParser::parseAnnotations(Function* F) {
	ObfuscationConfig finalConfig;

	// Get all annotations
	std::vector<std::string> annotations = llvm::obf::readAnnotations(F);

	if (annotations.empty()) {
		return finalConfig;
	}

	if (ObfVerbose) {
		errs() << "Found " << annotations.size() << " annotation(s) for function "
			<< F->getName() << "\n";
	}

	// Parse each annotation and merge
	for (const auto& ann : annotations) {
		if (ObfVerbose) errs() << "  Parsing: '" << ann << "'\n";

		StringRef AnnRef = StringRef(ann).trim();
		if (AnnRef.equals_insensitive("noobf"))
			continue;

		ObfuscationConfig parsedConfig = parseAnnotationString(ann);

		// Merge into final config
		for (auto& pc : parsedConfig.passes) {
			// Check if this pass already exists
			bool found = false;
			for (auto& existingPc : finalConfig.passes) {
				if (existingPc.passName == pc.passName) {
					// Merge parameters (new ones override)
					for (const auto& kv : pc.params) {
						existingPc.params[kv.first] = kv.second;
					}
					found = true;
					break;
				}
			}

			// If not found, add it
			if (!found) {
				finalConfig.passes.push_back(pc);
			}
		}

		// Propagate this annotation's top-level budget overrides too --
		// parseAnnotationString() already derived them from the passes'
		// params (see the loop at the end of that function), but only the
		// `.passes` vector was merged above. Without this, a per-function
		// `budgetMax=`/`budget=`/`budgetMultiplier=` annotation override
		// is parsed successfully yet silently discarded, leaving
		// ObfuscationConfig::budgetHardCap/budgetMultiplier at 0 (CLI-only
		// fallback) even though the annotation set them explicitly. Last
		// annotation to set a given field wins, consistent with the
		// per-pass param merge semantics above.
		if (parsedConfig.budgetMultiplier)
			finalConfig.budgetMultiplier = parsedConfig.budgetMultiplier;
		if (parsedConfig.budgetHardCap)
			finalConfig.budgetHardCap = parsedConfig.budgetHardCap;
	}

	if (ObfVerbose)
		errs() << "  Total passes enabled: " << finalConfig.passes.size() << "\n";

	for (const auto& pc : finalConfig.passes) {

		if (ObfVerbose) errs() << "    - " << pc.passName;

		if (!pc.params.empty()) {


			if (ObfVerbose) errs() << "(";

			bool first = true;
			for (const auto& kv : pc.params) {
				if (!first && ObfVerbose) errs() << ",";

				if (ObfVerbose)
					errs() << kv.first << "=" << kv.second;

				first = false;
			}
			if (ObfVerbose)
				errs() << ")";
		}
		if (ObfVerbose)
			errs() << "\n";
	}

	return finalConfig;
}

// ============================================================================
// Pass-Specific Config Helpers 
// ============================================================================

static std::string toLowerCopy(std::string S) {
	std::transform(S.begin(), S.end(), S.begin(),
		[](unsigned char c) { return (char)std::tolower(c); });
	return S;
}

static bool parseBoolLoose(const std::string& In, bool& Out) {
	std::string s = toLowerCopy(In);
	if (s == "1" || s == "true" || s == "yes" || s == "on") { Out = true; return true; }
	if (s == "0" || s == "false" || s == "no" || s == "off") { Out = false; return true; }
	return false;
}

// Historical parsers treated every value other than "0" as true. Keep that
// fallback for unknown tokens, but honor documented false spellings.
static bool parseBoolCompat(const std::string& In) {
	bool Out = false;
	if (parseBoolLoose(In, Out))
		return Out;
	return In != "0";
}

static std::unordered_map<std::string, std::string>
lowerParamKeys(const std::unordered_map<std::string, std::string>& In) {
	std::unordered_map<std::string, std::string> Out;
	Out.reserve(In.size());
	for (const auto& KV : In)
		Out[toLowerCopy(KV.first)] = KV.second;
	return Out;
}

static const std::string* findParam(
	const std::unordered_map<std::string, std::string>& P,
	std::initializer_list<const char*> Keys) {
	for (const char* Key : Keys) {
		auto It = P.find(Key);
		if (It != P.end())
			return &It->second;
	}
	return nullptr;
}

// ============================================================================
// Bogus control flow
// ============================================================================

BCFConfig BCFConfig::fromPassConfig(const PassConfig& pc) {
	BCFConfig cfg;
	cfg.enable = pc.enabled;
	auto P = lowerParamKeys(pc.params);

	try {
		if (const std::string* V = findParam(P, {"prob"}))
			cfg.prob = std::stoi(*V);
		if (const std::string* V = findParam(P, {"loop"}))
			cfg.loop = std::stoi(*V);
		if (const std::string* V = findParam(P, {"maxblocks", "max"}))
			cfg.maxBlocks = std::stoi(*V);
	}
	catch (const std::exception& e) {
		errs() << "Error parsing BCF parameters: " << e.what() << "\n";
		cfg.enable = false;
	}

	return cfg;
}

bool BCFConfig::validate() const {
	if (!enable) return true;

	if (prob < 0 || prob > 100) {
		errs() << "BCF: Invalid probability " << prob
			<< " (must be 0-100)\n";
		return false;
	}

	if (loop < 1 || loop > 10) {
		errs() << "BCF: Invalid loop count " << loop
			<< " (must be 1-10)\n";
		return false;
	}

	if (maxBlocks < 0 || maxBlocks > 100000) {
		errs() << "BCF: Invalid maxBlocks " << maxBlocks
			<< " (must be 0..100000)\n";
		return false;

	}
	return true;
}


// ============================================================================
// Flattening 
// ============================================================================

FlatteningConfig FlatteningConfig::fromPassConfig(const PassConfig& pc) {
	FlatteningConfig cfg;
	cfg.enable = pc.enabled;

	// Case-insensitive key handling.
	std::unordered_map<std::string, std::string> P;
	P.reserve(pc.params.size());
	for (const auto& kv : pc.params) {
		P[toLowerCopy(kv.first)] = kv.second;
	}

	auto getU = [&](const char* Key, unsigned& Dst) {
		auto it = P.find(Key);
		if (it == P.end()) return;
		Dst = (unsigned)std::stoul(it->second);
		};

	auto getB = [&](const char* Key, bool& Dst) {
		auto it = P.find(Key);
		if (it == P.end()) return;
		bool V;
		if (!parseBoolLoose(it->second, V))
			throw std::runtime_error(std::string("invalid bool for ") + Key);
		Dst = V;
		};

	try {
		if (P.count("minblocks")) getU("minblocks", cfg.MinBlocks);
		if (P.count("maxblocks")) getU("maxblocks", cfg.MaxBlocks);

		// Aliases
		if (P.count("min")) getU("min", cfg.MinBlocks);
		if (P.count("max")) getU("max", cfg.MaxBlocks);

		if (P.count("allowindirect")) getB("allowindirect", cfg.AllowIndirect);
		if (P.count("indirect")) getB("indirect", cfg.AllowIndirect);

		if (P.count("hybrid")) getB("hybrid", cfg.Hybrid);

		if (P.count("opaquestate")) getB("opaquestate", cfg.OpaqueState);
		if (P.count("opaque")) getB("opaque", cfg.OpaqueState);

		if (P.count("faketransitions")) getB("faketransitions", cfg.FakeTransitions);
		if (P.count("fake")) getB("fake", cfg.FakeTransitions);

		if (P.count("fakecases")) getU("fakecases", cfg.FakeCases);
		if (P.count("fakecase")) getU("fakecase", cfg.FakeCases);


		if (P.count("perdispatcherdomain")) getB("perdispatcherdomain", cfg.PerDispatcherDomain);
		if (P.count("domain")) getB("domain", cfg.PerDispatcherDomain);

		if (P.count("obfuscatestateptr")) getB("obfuscatestateptr", cfg.ObfuscateStatePtr);
		if (P.count("stateptr")) getB("stateptr", cfg.ObfuscateStatePtr);
		if (P.count("ptr")) getB("ptr", cfg.ObfuscateStatePtr);

		if (P.count("opaquealiasstateptr")) getB("opaquealiasstateptr", cfg.OpaqueAliasStatePtr);
		if (P.count("aliasptr")) getB("aliasptr", cfg.OpaqueAliasStatePtr);
		if (P.count("alias")) getB("alias", cfg.OpaqueAliasStatePtr);

	}
	catch (const std::exception& e) {
		errs() << "Error parsing Flattening parameters: " << e.what() << "\n";
		cfg.enable = false;
	}

	// Default behavior: if fake transitions are enabled but no fakeCases provided,
	// pick a small practical default.
	if (cfg.enable && cfg.FakeTransitions && cfg.FakeCases == 0)
		cfg.FakeCases = 2;

	return cfg;
}

bool FlatteningConfig::validate() const {
	if (!enable) return true;

	if (MinBlocks < 2 || MinBlocks > 100000) {
		errs() << "Flattening: Invalid MinBlocks " << MinBlocks
			<< " (must be 2..100000)\n";
		return false;
	}

	if (MaxBlocks < MinBlocks || MaxBlocks > 200000) {
		errs() << "Flattening: Invalid MaxBlocks " << MaxBlocks
			<< " (must be >= MinBlocks and <= 200000)\n";
		return false;
	}

	if (FakeCases > 64) {
		errs() << "Flattening: FakeCases too large (" << FakeCases
			<< ", must be <= 64)\n";
		return false;
	}

	return true;
}


// ============================================================================
// Split basic block
// ============================================================================

SplitConfig SplitConfig::fromPassConfig(const PassConfig& pc) {
	SplitConfig cfg;
	cfg.enable = pc.enabled;

	auto P = lowerParamKeys(pc.params);
	try {
		if (const std::string* V = findParam(P, {"num", "n"}))
			cfg.num = std::stoi(*V);
	}
	catch (const std::exception& e) {
		errs() << "Error parsing Split parameters: " << e.what() << "\n";
		cfg.enable = false;
	}

	return cfg;
}

bool SplitConfig::validate() const {
	if (!enable) return true;

	if (num < 2 || num > 10) {
		errs() << "Split: Invalid num " << num
			<< " (must be 2-10)\n";
		return false;
	}

	return true;
}


// ============================================================================
// Substitution
// ============================================================================

SubstitutionConfig SubstitutionConfig::fromPassConfig(const PassConfig& pc) {
	SubstitutionConfig cfg;
	cfg.enable = pc.enabled;

	auto P = lowerParamKeys(pc.params);
	try {
		if (const std::string* V = findParam(P, {"loop"}))
			cfg.loop = std::stoi(*V);
		if (const std::string* V = findParam(P, {"maxsites", "max", "sites"}))
			cfg.maxSites = (unsigned)std::stoul(*V);
	}
	catch (const std::exception& e) {
		errs() << "Error parsing Substitution parameters: " << e.what() << "\n";
		cfg.enable = false;
	}

	return cfg;
}

bool SubstitutionConfig::validate() const {
	if (!enable) return true;

	if (loop < 1 || loop > 10) {
		errs() << "Substitution: Invalid loop count " << loop
			<< " (must be 1-10)\n";
		return false;
	}
	if (maxSites > 100000) {
		errs() << "Substitution: Invalid maxSites " << maxSites
			<< " (must be 0..100000)\n";
		return false;

	}
	return true;
}


// ============================================================================
// ConstEnc
// ============================================================================

ConstEncConfig ConstEncConfig::fromPassConfig(const PassConfig& pc) {
	ConstEncConfig cfg;
	cfg.enable = pc.enabled;
	auto P = lowerParamKeys(pc.params);

	try {
		if (const std::string* V = findParam(P, {"prob"}))
			cfg.prob = std::stoi(*V);
		if (const std::string* V = findParam(P, {"maxsites"}))
			cfg.maxSites = (unsigned)std::stoul(*V);
		if (const std::string* V = findParam(P, {"minabs"}))
			cfg.minAbs = (unsigned)std::stoul(*V);
		if (const std::string* V = findParam(P, {"encint"}))
			cfg.encInt = parseBoolCompat(*V);
		if (const std::string* V = findParam(P, {"encfp"}))
			cfg.encFP = parseBoolCompat(*V);
		if (const std::string* V = findParam(P, {"wrapmba"}))
			cfg.wrapMBA = parseBoolCompat(*V);
	}
	catch (const std::exception& e) {
		errs() << "Error parsing ConstEnc parameters: " << e.what() << "\n";
		cfg.enable = false;
	}

	return cfg;
}

bool ConstEncConfig::validate() const {
	if (!enable) return true;

	if (prob < 0 || prob > 100) {
		errs() << "ConstEnc: Invalid probability " << prob << " (must be 0-100)\n";
		return false;
	}
	if (maxSites > 100000) {
		errs() << "ConstEnc: Invalid maxSites " << maxSites
			<< " (must be 0..100000)\n";
		return false;
	}

	return true;
}


// ============================================================================
// MBA
// ============================================================================

MBAConfig MBAConfig::fromPassConfig(const PassConfig& pc) {
	MBAConfig cfg;
	cfg.enable = pc.enabled;
	auto Params = lowerParamKeys(pc.params);
	try {
		// preset=<light|medium|high|max>: shortcut bundle applied BEFORE the
		// explicit knobs below, so any explicit param in the annotation overrides
		// the preset (same convention as the vm pass).
		if (const std::string* PresetVal = findParam(Params, {"preset"})) {
			const std::string P = toLowerCopy(*PresetVal);
			if (P == "light") {
				// Cheapest: basic MBA rewriting only, no inflation.
				cfg.prob = 40; cfg.maxDepth = 1;
				cfg.enableNonLinear = false; cfg.enableLayered = false;
			} else if (P == "medium") {
				// Noise-slot inflation (nonlinear + layered) — the historical default.
				cfg.prob = 50; cfg.maxDepth = 2;
				cfg.enableNonLinear = true; cfg.nonLinearWeight = 20;
				cfg.enableLayered = true;
			} else if (P == "high") {
				// Recommended: memory-free SLE zeros REPLACE the foldable noise-slot
				// inflation. Strongest per cost — resists SMT and linear-MBA simplifiers,
				// survives -O2.
				cfg.prob = 60; cfg.maxDepth = 2;
				cfg.enableNonLinear = false; cfg.enableLayered = false;
				cfg.enableSle = true; cfg.sleReplace = true;
				cfg.sleWeight = 100; cfg.sleCount = 1;
			} else if (P == "max") {
				// Everything stacked: noise-slot inflation + SLE (augment) + input zeros.
				cfg.prob = 80; cfg.maxDepth = 3;
				cfg.enableNonLinear = true; cfg.nonLinearWeight = 40;
				cfg.enableLayered = true;
				cfg.enableSle = true; cfg.sleReplace = false;
				cfg.sleWeight = 100; cfg.sleCount = 2;
				cfg.enableInputZero = true; cfg.inputZeroWeight = 100;
				cfg.inputZeroCount = 2;
			}
			// Unknown preset name: silently ignored — falls through to defaults +
			// whatever explicit knobs the annotation sets.
		}

		if (const std::string* V = findParam(Params, {"prob"}))
			cfg.prob = std::stoi(*V);
		if (const std::string* V = findParam(Params, {"maxdepth", "depth"}))
			cfg.maxDepth = (unsigned)std::stoul(*V);
		if (const std::string* V = findParam(Params, {"maxsites"}))
			cfg.maxSites = (unsigned)std::stoul(*V);

		// Advanced MBA
		if (const std::string* V = findParam(Params, {"termsmin", "lineartermsmin"}))
			cfg.linearTermsMin = (unsigned)std::stoul(*V);
		if (const std::string* V = findParam(Params, {"termsmax", "lineartermsmax"}))
			cfg.linearTermsMax = (unsigned)std::stoul(*V);

		if (const std::string* V = findParam(Params, {"enablenonlinear"}))
			cfg.enableNonLinear = parseBoolCompat(*V);
		if (const std::string* V = findParam(Params, {"nonlinearprob", "nonlinearweight"}))
			cfg.nonLinearWeight = (unsigned)std::stoul(*V);

		if (const std::string* V = findParam(Params, {"enablelayered"}))
			cfg.enableLayered = parseBoolCompat(*V);
		if (const std::string* V = findParam(Params, {"layeredwindow"}))
			cfg.layeredWindow = (unsigned)std::stoul(*V);
		if (const std::string* V = findParam(Params, {"layeredbudget"}))
			cfg.layeredBudget = (unsigned)std::stoul(*V);

		// Input-derived zeros (V1)
		if (const std::string* V = findParam(Params, {"inputzero", "enableinputzero"}))
			cfg.enableInputZero = parseBoolCompat(*V);
		if (const std::string* V = findParam(Params, {"inputzeroweight"}))
			cfg.inputZeroWeight = (unsigned)std::stoul(*V);
		if (const std::string* V = findParam(Params, {"inputzeroreplace"}))
			cfg.inputZeroReplace = parseBoolCompat(*V);
		if (const std::string* V = findParam(Params, {"inputzerocount"}))
			cfg.inputZeroCount = (unsigned)std::stoul(*V);

		// SLE pool (V2)
		if (const std::string* V = findParam(Params, {"sle", "enablesle"}))
			cfg.enableSle = parseBoolCompat(*V);
		if (const std::string* V = findParam(Params, {"sleweight"}))
			cfg.sleWeight = (unsigned)std::stoul(*V);
		if (const std::string* V = findParam(Params, {"slecount"}))
			cfg.sleCount = (unsigned)std::stoul(*V);
		if (const std::string* V = findParam(Params, {"slereplace"}))
			cfg.sleReplace = parseBoolCompat(*V);
	}
	catch (const std::exception& e) {
		errs() << "Error parsing MBA parameters: " << e.what() << "\n";
		cfg.enable = false;
	}
	return cfg;
}

bool MBAConfig::validate() const {
	if (!enable)
		return true;

	if (prob < 0 || prob > 100) {
		errs() << "MBA: Invalid probability " << prob << " (must be 0-100)\n";
		return false;
	}
	if (maxDepth < 1 || maxDepth > 10) {
		errs() << "MBA: Invalid maxDepth " << maxDepth << " (must be 1-10)\n";
		return false;

	}
	if (maxSites < 1 || maxSites > 5000) {
		errs() << "MBA: Invalid maxSites " << maxSites << " (must be 1-5000)\n";
		return false;
	}

	// Advanced MBA validation
	if (linearTermsMin < 1 || linearTermsMin > 64) {
		errs() << "MBA: Invalid linearTermsMin " << linearTermsMin << " (must be 1-64)\n";
		return false;

	}
	if (linearTermsMax < linearTermsMin || linearTermsMax > 96) {
		errs() << "MBA: Invalid linearTermsMax " << linearTermsMax
			<< " (must be >= linearTermsMin and <= 96)\n";
		return false;

	}
	if (nonLinearWeight > 100) {
		errs() << "MBA: Invalid nonLinearWeight " << nonLinearWeight << " (must be 0-100)\n";
		return false;

	}
	if (layeredWindow > 256) {
		errs() << "MBA: Invalid layeredWindow " << layeredWindow << " (must be 0-256)\n";
		return false;

	}
	if (layeredBudget > 32) {
		errs() << "MBA: Invalid layeredBudget " << layeredBudget << " (must be 0-32)\n";
		return false;

	}
	if (inputZeroWeight > 100) {
		errs() << "MBA: Invalid inputZeroWeight " << inputZeroWeight << " (must be 0-100)\n";
		return false;
	}
	if (inputZeroCount < 1 || inputZeroCount > 8) {
		errs() << "MBA: Invalid inputZeroCount " << inputZeroCount << " (must be 1-8)\n";
		return false;
	}
	if (sleWeight > 100) {
		errs() << "MBA: Invalid sleWeight " << sleWeight << " (must be 0-100)\n";
		return false;
	}
	if (sleCount < 1 || sleCount > 8) {
		errs() << "MBA: Invalid sleCount " << sleCount << " (must be 1-8)\n";
		return false;
	}
	return true;
}

// ============================================================================
// Semantic diffusion
// ============================================================================

SemanticDiffusionConfig SemanticDiffusionConfig::fromPassConfig(const PassConfig& pc) {
	SemanticDiffusionConfig cfg;
	cfg.enable = pc.enabled;
	auto P = lowerParamKeys(pc.params);
	try {
		if (const std::string* V = findParam(P, {"prob"}))
			cfg.prob = std::stoi(*V);
		if (const std::string* V = findParam(P, {"slots"}))
			cfg.slots = std::stoi(*V);
		if (const std::string* V = findParam(P, {"maxsites", "max", "sites"}))
			cfg.maxSites = std::stoi(*V);
	}
	catch (const std::exception& e) {
		errs() << "Error parsing SemanticDiffusion parameters: " << e.what() << "\n";
		cfg.enable = false;
	}
	return cfg;

}

bool SemanticDiffusionConfig::validate() const {
	if (!enable) return true;
	if (prob < 1 || prob > 100) return false;
	if (slots < 1 || slots > 8) return false;
	if (maxSites < 1 || maxSites > 2000) return false;
	return true;

}


// ============================================================================
// String encryption
// ============================================================================

StringEncryptionConfig
StringEncryptionConfig::fromPassConfig(const PassConfig& pc) {
	StringEncryptionConfig cfg;
	cfg.enable = pc.enabled;
	auto P = lowerParamKeys(pc.params);

	try {
		// minlen / minLength / min — minimum string length
		if (const std::string* V = findParam(P, {"minlen", "minlength", "min"}))
			cfg.minLength = std::stoi(*V);

		// aes=0|1  — enable/disable AES-CTR. The explicit aes= knob opts out of the
		// chacha default entirely: aes=1 selects AES, aes=0 selects the XOR fallback.
		// cipher= below still overrides (it is parsed later).
		if (const std::string* V = findParam(P, {"aes"})) {
			cfg.useAES = parseBoolCompat(*V);
			cfg.useChaCha = false;
		}

		// keysplit=0|1  — split key across segments (default: 1)
		if (const std::string* V = findParam(P, {"keysplit"}))
			cfg.keySplit = parseBoolCompat(*V);

		// cipher=chacha|aes|xor  (default: chacha, tableless). aes -> AES-128-CTR;
		// xor -> legacy single-byte fallback.
		if (const std::string* V = findParam(P, {"cipher"})) {
			const std::string v = toLowerCopy(*V);
			if (v == "chacha")   { cfg.useChaCha = true;  cfg.useAES = true;  }
			else if (v == "aes") { cfg.useChaCha = false; cfg.useAES = true;  }
			else if (v == "xor") { cfg.useChaCha = false; cfg.useAES = false; }
			else {
				errs() << "[strenc] invalid cipher=" << *V
					<< " (expected chacha, aes, or xor); ignored\n";
			}
		}

		// skipfmt / skipformat = 0|1  (default: 1) — skip strings containing '%'.
		// encfmt / encryptformat is the inverse alias: encfmt=1 → skipFormat=false.
		auto boolParam = [&](std::initializer_list<const char*> keys,
		                     bool& out, bool invert) {
			const std::string* Val = findParam(P, keys);
			if (!Val) return;
			bool v = false;
			if (!parseBoolLoose(*Val, v)) {
				errs() << "[strenc] invalid " << *keys.begin() << "=" << *Val
					<< " (expected 0/1, true/false, on/off, yes/no); ignored\n";
				return;
			}
			out = invert ? !v : v;
		};
		boolParam({"skipfmt", "skipformat"}, cfg.skipFormat, false);
		boolParam({"encfmt", "encryptformat"}, cfg.skipFormat, true);
	}
	catch (const std::exception& e) {
		errs() << "[strenc] error parsing params: " << e.what() << "\n";
		cfg.enable = false;
	}

	return cfg;
}

bool StringEncryptionConfig::validate() const {
	if (!enable) return true;

	if (minLength < 1 || minLength > 100) {
		errs() << "[strenc] invalid minLength=" << minLength
			<< " (must be 1�100)\n";
		return false;
	}
	return true;
}

// ============================================================================
// Function merging
// ============================================================================

FunctionMergingConfig FunctionMergingConfig::fromPassConfig(const PassConfig& pc) {
	FunctionMergingConfig cfg;
	cfg.enable = pc.enabled;

	// Case-insensitive key handling.
	std::unordered_map<std::string, std::string> P;
	P.reserve(pc.params.size());
	for (const auto& kv : pc.params) {
		P[toLowerCopy(kv.first)] = kv.second;
	}

	auto getU = [&](const char* Key, unsigned& Dst) {
		auto it = P.find(Key);
		if (it == P.end()) return;
		Dst = (unsigned)std::stoul(it->second);
		};

	auto getB = [&](const char* Key, bool& Dst) {
		auto it = P.find(Key);
		if (it == P.end()) return;
		bool V;
		if (!parseBoolLoose(it->second, V))
			throw std::runtime_error(std::string("invalid bool for ") + Key);
		Dst = V;
		};

	try {
		// group=NAME  — bucket label. Stored raw (case preserved), so look it
		// up from the original (non-lowercased) params map.
		for (const auto& KV : pc.params) {
			if (toLowerCopy(KV.first) == "group") {
				cfg.group = KV.second;
				break;
			}
		}

		if (P.count("chunk")) getU("chunk", cfg.chunk);
		if (P.count("c"))     getU("c", cfg.chunk);

		if (P.count("opaquesel")) getB("opaquesel", cfg.opaqueSel);
		if (P.count("opaque"))    getB("opaque", cfg.opaqueSel);

		if (P.count("dispatch")) {
			std::string V = toLowerCopy(P.at("dispatch"));
			if (V == "switch" || V == "indirectbr")
				cfg.dispatch = V;
			else
				throw std::runtime_error("invalid dispatch '" + V + "'");
		}

		if (P.count("mininsts")) getU("mininsts", cfg.minInsts);
		if (P.count("min"))      getU("min", cfg.minInsts);

		if (P.count("maxinsts")) getU("maxinsts", cfg.maxInsts);
		if (P.count("max"))      getU("max", cfg.maxInsts);

		if (P.count("stripdbg")) getB("stripdbg", cfg.stripDbg);

		if (P.count("thunkaddrtaken")) getB("thunkaddrtaken", cfg.thunkAddrTaken);
		if (P.count("thunk"))          getB("thunk", cfg.thunkAddrTaken);

		if (P.count("dissimilar")) getB("dissimilar", cfg.dissimilar);
		if (P.count("dissim"))     getB("dissim", cfg.dissimilar);

		if (P.count("laundersel")) getB("laundersel", cfg.launderSel);
		if (P.count("launder"))    getB("launder", cfg.launderSel);
	}
	catch (const std::exception& e) {
		errs() << "Error parsing FunctionMerging parameters: " << e.what() << "\n";
		cfg.enable = false;
	}

	return cfg;
}

bool FunctionMergingConfig::validate() const {
	if (!enable) return true;

	if (chunk < 2 || chunk > 16) {
		errs() << "FunctionMerging: Invalid chunk " << chunk
			<< " (must be 2..16)\n";
		return false;
	}
	if (minInsts < 1) {
		errs() << "FunctionMerging: Invalid minInsts " << minInsts
			<< " (must be >= 1)\n";
		return false;
	}
	if (maxInsts < minInsts || maxInsts > 100000) {
		errs() << "FunctionMerging: Invalid maxInsts " << maxInsts
			<< " (must be >= minInsts and <= 100000)\n";
		return false;
	}
	if (dispatch != "switch" && dispatch != "indirectbr") {
		errs() << "FunctionMerging: Invalid dispatch '" << dispatch << "'\n";
		return false;
	}

	return true;
}

// ============================================================================
// Anti-decompilation
// ============================================================================

int AntiDecompilerConfig::effectiveProb(std::string_view techName) const {
	if (techName == "asmGadgets"     && asmProb         >= 0) return asmProb;
	if (techName == "indirectBr"     && ibrProb         >= 0) return ibrProb;
	if (techName == "deadDecoy"      && decoyProb       >= 0) return decoyProb;
	if (techName == "callTrampoline" && callProb        >= 0) return callProb;
	if (techName == "aliasConfusion" && aliasProb       >= 0) return aliasProb;
	if (techName == "fakeLoop"       && fakeLoopProb    >= 0) return fakeLoopProb;
	if (techName == "rdtscStretch"   && rdtscProb       >= 0) return rdtscProb;
	if (techName == "constLaunder"   && constLaunderProb >= 0) return constLaunderProb;
	return prob;
}

unsigned AntiDecompilerConfig::effectiveStrength(std::string_view techName) const {
	if (techName == "deadDecoy"      && decoyStrength >= 0)
		return (unsigned)decoyStrength;
	if (techName == "stackPollution" && stackStrength >= 0)
		return (unsigned)stackStrength;
	return strength;
}

AntiDecompilerConfig AntiDecompilerConfig::fromPassConfig(const PassConfig& pc) {
	AntiDecompilerConfig cfg;
	cfg.enable = pc.enabled;
	auto P = lowerParamKeys(pc.params);

	try {
		if (const std::string* V = findParam(P, {"prob"}))
			cfg.prob = std::stoi(*V);
		if (const std::string* V = findParam(P, {"maxsites"}))
			cfg.maxSites = (unsigned)std::stoul(*V);
		if (const std::string* V = findParam(P, {"strength"}))
			cfg.strength = (unsigned)std::stoul(*V);

		auto boolParam = [&](std::initializer_list<const char*> keys) -> std::optional<bool> {
			const std::string* Val = findParam(P, keys);
			if (!Val) return std::nullopt;
			return parseBoolCompat(*Val);
		};

		if (auto v = boolParam({"indirectbr", "enableindirectbr", "ibr"}))
			cfg.enableIndirectBr = *v;
		if (auto v = boolParam({"asmantidisasm", "enableasmantidisasm", "asm"}))
			cfg.enableAsmAntiDisasm = *v;
		if (auto v = boolParam({"stackpollution", "enablestackpollution", "stack"}))
			cfg.enableStackPollution = *v;
		if (auto v = boolParam({"deadcodedecoys", "enabledeadcodedecoys", "decoy"}))
			cfg.enableDeadCodeDecoys = *v;
		if (auto v = boolParam({"callobfuscation", "enablecallobfuscation", "call"}))
			cfg.enableCallObfuscation = *v;
		if (auto v = boolParam({"aliasconfusion", "enablealiasconfusion", "alias"}))
			cfg.enableAliasConfusion = *v;
		if (auto v = boolParam({"fakeloop", "enablefakeloop", "loop"}))
			cfg.enableFakeLoop = *v;
		if (auto v = boolParam({"rdtscstretch", "enablerdtscstretch", "rdtsc"}))
			cfg.enableRdtscStretch = *v;
		if (auto v = boolParam({"constlaunder", "enableconstlaunder", "clndr"}))
			cfg.enableConstLaunder = *v;

		if (const std::string* V = findParam(P, {"asmprob"}))
			cfg.asmProb = std::stoi(*V);
		if (const std::string* V = findParam(P, {"ibrprob"}))
			cfg.ibrProb = std::stoi(*V);
		if (const std::string* V = findParam(P, {"decoyprob"}))
			cfg.decoyProb = std::stoi(*V);
		if (const std::string* V = findParam(P, {"callprob"}))
			cfg.callProb = std::stoi(*V);
		if (const std::string* V = findParam(P, {"aliasprob"}))
			cfg.aliasProb = std::stoi(*V);
		if (const std::string* V = findParam(P, {"fakeloopprob"}))
			cfg.fakeLoopProb = std::stoi(*V);
		if (const std::string* V = findParam(P, {"rdtscprob"}))
			cfg.rdtscProb = std::stoi(*V);
		if (const std::string* V = findParam(P, {"constlaunderprob"}))
			cfg.constLaunderProb = std::stoi(*V);

		if (const std::string* V = findParam(P, {"decoystrength"}))
			cfg.decoyStrength = std::stoi(*V);
		if (const std::string* V = findParam(P, {"stackstrength"}))
			cfg.stackStrength = std::stoi(*V);

		if (const std::string* V = findParam(P, {"gadgets"}))
			cfg.gadgetsFile = *V;
		if (const std::string* V = findParam(P, {"asminline"}))
			cfg.inlineAsm = *V;

		auto splitCsv = [](const std::string& s) {
			std::vector<std::string> out;
			std::string cur;
			for (char c : s) {
				if (c == ',') {
					if (!cur.empty()) { out.push_back(cur); cur.clear(); }
				} else if (c != ' ' && c != '\t') {
					cur.push_back(c);
				}
			}
			if (!cur.empty()) out.push_back(cur);
			return out;
		};
		if (const std::string* V = findParam(P, {"techniques"}))
			cfg.techniquesAllowed = splitCsv(*V);
		if (const std::string* V = findParam(P, {"categories"}))
			cfg.categoriesAllowed = splitCsv(*V);
	}
	catch (const std::exception& e) {
		errs() << "Error parsing AntiDecompiler parameters: " << e.what() << "\n";
		cfg.enable = false;
	}

	return cfg;
}

bool AntiDecompilerConfig::validate() const {
	if (!enable) return true;
	if (prob < 1 || prob > 100) {
		errs() << "AntiDecompiler: Invalid prob " << prob << " (must be 1-100)\n";
		return false;
	}
	if (maxSites < 1 || maxSites > 500) {
		errs() << "AntiDecompiler: Invalid maxSites " << maxSites << " (must be 1-500)\n";
		return false;
	}
	if (strength > 3) {
		errs() << "AntiDecompiler: Invalid strength " << strength << " (must be 0-3)\n";
		return false;
	}
	auto checkProb = [&](const char* name, int v) {
		if (v == -1) return true;
		if (v < 1 || v > 100) {
			errs() << "AntiDecompiler: Invalid " << name << " " << v
			       << " (must be 1-100 or -1)\n";
			return false;
		}
		return true;
	};
	if (!checkProb("asmProb",          asmProb))          return false;
	if (!checkProb("ibrProb",          ibrProb))          return false;
	if (!checkProb("decoyProb",        decoyProb))        return false;
	if (!checkProb("callProb",         callProb))         return false;
	if (!checkProb("aliasProb",        aliasProb))        return false;
	if (!checkProb("fakeLoopProb",     fakeLoopProb))     return false;
	if (!checkProb("rdtscProb",        rdtscProb))        return false;
	if (!checkProb("constLaunderProb", constLaunderProb)) return false;
	if (decoyStrength != -1 && (decoyStrength < 0 || decoyStrength > 3)) {
		errs() << "AntiDecompiler: Invalid decoyStrength " << decoyStrength
		       << " (must be 0-3 or -1)\n";
		return false;
	}
	if (stackStrength != -1 && (stackStrength < 0 || stackStrength > 3)) {
		errs() << "AntiDecompiler: Invalid stackStrength " << stackStrength
		       << " (must be 0-3 or -1)\n";
		return false;
	}
	return true;
}

// ============================================================================
// Virtual calls
// ============================================================================

VirtualCallConfig VirtualCallConfig::fromPassConfig(const PassConfig& pc) {
	VirtualCallConfig cfg;
	cfg.enable = pc.enabled;
	auto P = lowerParamKeys(pc.params);

	try {
		if (const std::string* V = findParam(P, {"prob"}))
			cfg.prob = std::stoi(*V);
		if (const std::string* V = findParam(P, {"maxsites", "max", "sites"}))
			cfg.maxSites = (unsigned)std::stoul(*V);

		if (const std::string* V = findParam(P, {"opaquevtablenames", "opaquenames"}))
			cfg.opaqueVTableNames = parseBoolCompat(*V);
		if (const std::string* V = findParam(P, {"adddecoyentries", "decoys"}))
			cfg.addDecoyEntries = parseBoolCompat(*V);
		if (const std::string* V = findParam(P, {"decoymin"}))
			cfg.decoyMin = (unsigned)std::stoul(*V);
		if (const std::string* V = findParam(P, {"decoymax"}))
			cfg.decoyMax = (unsigned)std::stoul(*V);

		if (const std::string* V = findParam(P, {"varyindexpercallsite", "varyindex"}))
			cfg.varyIndexPerCallsite = parseBoolCompat(*V);
		if (const std::string* V = findParam(P, {"indexstrength"}))
			cfg.indexStrength = (unsigned)std::stoul(*V);

		if (const std::string* V = findParam(P, {"mergevtables", "merge"}))
			cfg.mergeVTables = parseBoolCompat(*V);

		if (const std::string* V = findParam(P, {"encrypttable", "enctable"}))
			cfg.encryptTable = parseBoolCompat(*V);
	}
	catch (const std::exception& e) {
		errs() << "Error parsing VirtualCall parameters: " << e.what() << "\n";
		cfg.enable = false;
	}

	return cfg;
}

bool VirtualCallConfig::validate() const {
	if (!enable)
		return true;

	if (prob < 0 || prob > 100) {
		errs() << "VirtualCall: Invalid probability " << prob
			<< " (must be 0-100)\n";
		return false;
	}
	if (maxSites > 100000) {
		errs() << "VirtualCall: Invalid maxSites " << maxSites
			<< " (must be 0..100000)\n";
		return false;

	}
	if (indexStrength > 3) return false;
	if (decoyMax < decoyMin) return false;
	if (decoyMax > 64) return false;

	return true;
}


// ============================================================================
// Optimization shield
// ============================================================================

ShieldConfig ShieldConfig::fromPassConfig(const PassConfig& pc) {
	ShieldConfig cfg;
	cfg.enable = pc.enabled;
	auto P = lowerParamKeys(pc.params);
	try {
		if (const std::string* V = findParam(P, {"maxsites"}))
			cfg.maxSites = std::stoul(*V);
		if (const std::string* V = findParam(P, {"volatile", "volatilebarriers"}))
			cfg.volatileBarriers = parseBoolCompat(*V);
		if (const std::string* V = findParam(P, {"identity", "opaqueidentities"}))
			cfg.opaqueIdentities = parseBoolCompat(*V);
		if (const std::string* V = findParam(P, {"dse", "deadstoreprotect"}))
			cfg.deadStoreProtect = parseBoolCompat(*V);
		if (const std::string* V = findParam(P, {"cfg", "cfgguards"}))
			cfg.cfgGuards = parseBoolCompat(*V);
	}
	catch (const std::exception& e) {
		errs() << "Error parsing Shield parameters: " << e.what() << "\n";
		cfg.enable = false;
	}
	return cfg;

}

bool ShieldConfig::validate() const {
	if (maxSites > 10000)
		return false;
	return true;

}

// ============================================================================
// indbr / icall / indgv
// ============================================================================

IndirectSiteConfig IndirectSiteConfig::fromPassConfig(const PassConfig& pc,
	const char* passLabel) {
	IndirectSiteConfig cfg;
	cfg.enable = pc.enabled;
	auto P = lowerParamKeys(pc.params);
	bool probSet = false;
	bool sitesSet = false;
	try {
		if (const std::string* V = findParam(P, {"prob"})) {
			cfg.prob = std::stoi(*V);
			probSet = true;
		}
		if (const std::string* V = findParam(P, {"maxsites", "max", "sites"})) {
			cfg.maxSites = (unsigned)std::stoul(*V);
			sitesSet = true;
		}
		if (const std::string* V = findParam(P, {"level"}))
			cfg.level = (unsigned)std::stoul(*V);

		if (cfg.level && !probSet) {
			if (cfg.level == 1) cfg.prob = 40;
			else if (cfg.level == 2) cfg.prob = 70;
			else cfg.prob = 100;
		}
		if (cfg.level && !sitesSet) {
			if (cfg.level == 1) cfg.maxSites = 16;
			else if (cfg.level == 2) cfg.maxSites = 64;
			else cfg.maxSites = 0;
		}

		if (const std::string* V = findParam(P, {"scope"})) {
			std::string Scope = toLowerCopy(*V);
			cfg.moduleScope = (Scope == "module" || Scope == "mod");
		}
	}
	catch (const std::exception& e) {
		errs() << "Error parsing " << passLabel << " parameters: " << e.what() << "\n";
		cfg.enable = false;
	}
	return cfg;
}

bool IndirectSiteConfig::validate(const char* passLabel) const {
	if (!enable) return true;
	if (prob < 0 || prob > 100) {
		errs() << passLabel << ": invalid prob " << prob << " (must be 0-100)\n";
		return false;
	}
	if (maxSites > 100000) {
		errs() << passLabel << ": invalid maxSites " << maxSites
		       << " (must be 0..100000)\n";
		return false;
	}
	if (level > 3) {
		errs() << passLabel << ": invalid level " << level << " (must be 0-3)\n";
		return false;
	}
	return true;
}