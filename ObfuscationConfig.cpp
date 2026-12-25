#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/Utils.h"


#include "llvm/Transforms/Obfuscator/PassIds.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"

#include "llvm/IR/Function.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <regex>
#include <stdexcept>
#include <cctype>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <vector>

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
	// Handle "obf:" prefix
	std::regex obfPrefixRe(R"(obf\s*:\s*(.+))");
	std::smatch m;

	if (std::regex_search(annotation, m, obfPrefixRe)) {
		return m[1].str();
	}

	// No prefix, return as-is
	return annotation;
}

bool AnnotationParser::parseParams(
	const std::string& paramStr,
	std::unordered_map<std::string, std::string>& params,
	std::string& error) {
	params.clear();
	size_t I = 0;
	auto SkipWS = [&]() {
		while (I < paramStr.size() &&
		       std::isspace(static_cast<unsigned char>(paramStr[I])))
			++I;
	};
	auto IsKeyStart = [](unsigned char C) {
		return std::isalpha(C) || C == '_';
	};
	auto IsKeyChar = [](unsigned char C) {
		return std::isalnum(C) || C == '_';
	};

	SkipWS();
	if (I == paramStr.size())
		return true;

	while (I < paramStr.size()) {
		SkipWS();
		if (I == paramStr.size()) {
			error = "unexpected end after ','";
			return false;
		}
		if (!IsKeyStart(static_cast<unsigned char>(paramStr[I]))) {
			error = "expected parameter name near '" + paramStr.substr(I) + "'";
			return false;
		}

		size_t KeyStart = I++;
		while (I < paramStr.size() &&
		       IsKeyChar(static_cast<unsigned char>(paramStr[I])))
			++I;
		std::string Key = paramStr.substr(KeyStart, I - KeyStart);
		SkipWS();
		if (I == paramStr.size() || paramStr[I] != '=') {
			error = "expected '=' after parameter '" + Key + "'";
			return false;
		}
		++I;
		SkipWS();
		if (I == paramStr.size()) {
			error = "missing value for parameter '" + Key + "'";
			return false;
		}

		std::string Value;
		bool WasQuoted = false;
		if (paramStr[I] == '"') {
			WasQuoted = true;
			++I;
			bool Closed = false;
			while (I < paramStr.size()) {
				char C = paramStr[I++];
				if (C == '\\' && I < paramStr.size()) {
					Value += paramStr[I++];
					continue;
				}
				if (C == '"') {
					Closed = true;
					break;
				}
				Value += C;
			}
			if (!Closed) {
				error = "unterminated quoted value for parameter '" + Key + "'";
				return false;
			}
			SkipWS();
			if (I < paramStr.size() && paramStr[I] != ',') {
				error = "unexpected text after quoted value for parameter '" + Key + "'";
				return false;
			}
		} else {
			size_t ValueStart = I;
			int Nested = 0;
			bool InQuote = false;
			char Quote = 0;
			for (; I < paramStr.size(); ++I) {
				char C = paramStr[I];
				if (InQuote) {
					if (C == '\\' && I + 1 < paramStr.size()) {
						++I;
						continue;
					}
					if (C == Quote)
						InQuote = false;
					continue;
				}
				if (C == '"' || C == '\'') {
					InQuote = true;
					Quote = C;
				} else if (C == '(') {
					++Nested;
				} else if (C == ')') {
					if (Nested == 0) {
						error = "unmatched ')' in value for parameter '" + Key + "'";
						return false;
					}
					--Nested;
				} else if (C == ',' && Nested == 0) {
					break;
				}
			}
			if (InQuote || Nested != 0) {
				error = "unbalanced quote or parentheses in value for parameter '" + Key + "'";
				return false;
			}
			Value = StringRef(paramStr).slice(ValueStart, I).trim().str();
		}

		if (Value.empty() && !WasQuoted) {
			error = "empty value for parameter '" + Key + "'";
			return false;
		}
		std::string CanonicalKey = Key;
		std::transform(CanonicalKey.begin(), CanonicalKey.end(),
		               CanonicalKey.begin(), [](unsigned char C) {
			               return static_cast<char>(std::tolower(C));
		               });
		for (const auto& Existing : params) {
			std::string ExistingKey = Existing.first;
			std::transform(ExistingKey.begin(), ExistingKey.end(),
			               ExistingKey.begin(), [](unsigned char C) {
				               return static_cast<char>(std::tolower(C));
			               });
			if (ExistingKey == CanonicalKey) {
				error = "duplicate parameter '" + Key + "'";
				return false;
			}
		}
		params.emplace(std::move(Key), std::move(Value));

		SkipWS();
		if (I == paramStr.size())
			return true;
		if (paramStr[I] != ',') {
			error = "expected ',' near '" + paramStr.substr(I) + "'";
			return false;
		}
		++I;
		SkipWS();
		if (I == paramStr.size()) {
			error = "unexpected end after ','";
			return false;
		}
	}
	return true;
}


static std::string canonicalParamKey(StringRef Input) {
	std::string Lower = Input.lower();
	static const std::unordered_map<std::string, std::string> Names = {
		{"maxsites", "maxSites"}, {"minblocks", "minBlocks"},
		{"maxblocks", "maxBlocks"}, {"mininsts", "minInsts"},
		{"maxinsts", "maxInsts"}, {"maxdepth", "maxDepth"},
		{"lineartermsmin", "linearTermsMin"}, {"lineartermsmax", "linearTermsMax"},
		{"enablenonlinear", "enableNonLinear"}, {"nonlinearweight", "nonLinearWeight"},
		{"nonlinearprob", "nonLinearProb"}, {"enablelayered", "enableLayered"},
		{"layeredwindow", "layeredWindow"}, {"layeredbudget", "layeredBudget"},
		{"enableinputzero", "enableInputZero"}, {"inputzeroweight", "inputZeroWeight"},
		{"inputzeroreplace", "inputZeroReplace"}, {"inputzerocount", "inputZeroCount"},
		{"enablesle", "enableSle"}, {"sleweight", "sleWeight"},
		{"slecount", "sleCount"}, {"slereplace", "sleReplace"},
		{"minabs", "minAbs"}, {"encint", "encInt"}, {"encfp", "encFP"}, {"wrapmba", "wrapMBA"},
		{"min_insts", "minInsts"}, {"max_outlines", "maxOutlines"},
		{"maxoutlines", "maxOutlines"},
		{"mba_state", "mba_state"}, {"mbastate", "mba_state"},
		{"rodata_split", "rodatasplit"}, {"var_split", "varsplit"},
		{"frame_size", "framesize"}, {"framesize", "framesize"},
		{"dynamic_shift", "dynamicshift"}, {"dynamicshift", "dynamicshift"},
		{"sp_perturb", "spperturb"}, {"spperturb", "spperturb"},
		{"asmprob", "asmProb"}, {"ibrprob", "ibrProb"}, {"decoyprob", "decoyProb"},
		{"callprob", "callProb"}, {"aliasprob", "aliasProb"},
		{"fakeloopprob", "fakeLoopProb"}, {"rdtscprob", "rdtscProb"},
		{"constlaunderprob", "constLaunderProb"},
		{"decoystrength", "decoyStrength"}, {"stackstrength", "stackStrength"},
		{"asmantidisasm", "asmAntiDisasm"},
		{"indirectbr", "indirectBr"}, {"stackpollution", "stackPollution"},
		{"deadcodedecoys", "deadCodeDecoys"}, {"callobfuscation", "callObfuscation"},
		{"aliasconfusion", "aliasConfusion"}, {"fakeloop", "fakeLoop"},
		{"rdtscstretch", "rdtscStretch"}, {"constlaunder", "constLaunder"},
		{"asminline", "asmInline"}, {"addispatchthreshold", "adDispatchThreshold"},
		{"adhandlerthreshold", "adHandlerThreshold"},
		{"addispatchinterval", "adDispatchInterval"},
		{"adhandlerprob", "adHandlerProb"}, {"bindantidebug", "bindAntiDebug"},
		{"handlervariants", "handlerVariants"}, {"handlerdecoys", "handlerDecoys"},
		{"nestedvmopcodes", "nestedVMOpcodes"}, {"nestedvmhardened", "nestedVMHardened"},
		{"threadeddispatch", "threadedDispatch"}, {"keyeddispatch", "keyedDispatch"},
		{"superops", "superOps"}, {"randisa", "randISA"},
		{"enginepoolsize", "enginePoolSize"}, {"metamorphicengines", "metamorphicEngines"},
		{"perfnengine", "perFnEngine"},
		{"text", "text"}, {"msg", "msg"}, {"value", "value"}
	};
	auto It = Names.find(Lower);
	return It == Names.end() ? Lower : It->second;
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
		if (config.passName.empty()) {
			errs() << "Error parsing obfuscation pass: empty pass name\n";
			return config;
		}
		config.enabled = true;
		return config;
	}

	config.passName = llvm::obf::normalizePassId(
		StringRef(spec.substr(0, parenPos)).trim().lower());
	if (config.passName.empty()) {
		errs() << "Error parsing obfuscation pass: empty pass name\n";
		return config;
	}

	// Extract content between outermost parens (handles nesting), rejecting
	// unmatched delimiters and trailing tokens instead of silently accepting
	// a partially parsed annotation.
	int depth = 0;
	char quote = 0;
	bool escaped = false;
	size_t start = std::string::npos, end = std::string::npos;
	for (size_t i = parenPos; i < spec.size(); i++) {
		char C = spec[i];
		if (quote) {
			if (escaped) {
				escaped = false;
			} else if (C == '\\') {
				escaped = true;
			} else if (C == quote) {
				quote = 0;
			}
			continue;
		}
		if (C == '"' || C == '\'') {
			quote = C;
			continue;
		}
		if (C == '(') {
			if (depth++ == 0) start = i + 1;
		} else if (C == ')') {
			if (depth == 0) {
				errs() << "Error parsing obfuscation pass: unexpected ')': "
				       << spec << "\n";
				return config;
			}
			if (--depth == 0) {
				end = i;
				if (!StringRef(spec).drop_front(i + 1).trim().empty()) {
					errs() << "Error parsing obfuscation pass: trailing text after ')': "
					       << spec << "\n";
					return config;
				}
				break;
			}
		}
	}
	if (quote || depth != 0 || start == std::string::npos || end == std::string::npos) {
		errs() << "Error parsing obfuscation pass: unbalanced quote or parentheses: "
		       << spec << "\n";
		return config;
	}

	const std::string Inner = spec.substr(start, end - start);
	// strenc_stub contains nested pass specifications rather than key=value
	// parameters; retain its raw body for the dedicated nested parser.
	if (config.passName == "aes_stub" || config.passName == "strenc_stub" ||
	    config.passName == "strenc-stub") {
		config.rawInner = Inner;
	} else {
		std::string Error;
		if (!parseParams(Inner, config.params, Error)) {
			errs() << "Error parsing parameters for pass '" << config.passName
			       << "': " << Error << "\n";
			return config;
		}
		std::unordered_map<std::string, std::string> Canonical;
		for (auto& KV : config.params)
			Canonical.emplace(canonicalParamKey(KV.first), std::move(KV.second));
		config.params = std::move(Canonical);
	}

	config.enabled = true;
	return config;
}

bool AnnotationParser::validatePassConfig(const PassConfig& config) {
	if (!llvm::obf::isKnownCanonicalPassId(config.passName)) {
		errs() << "Error: unknown obfuscation pass: " << config.passName << "\n";
		return false;
	}

	// These three related passes intentionally expose a small, explicit option
	// surface. Reject misspelled knobs instead of silently running defaults.
	if (config.passName == "stub") {
		for (const auto& KV : config.params) {
			if (KV.first != "exported" && KV.first != "icall") {
				errs() << "Error: unknown parameter '" << KV.first
				       << "' for pass 'stub'\n";
				return false;
			}
		}
	}

	if (config.passName == "indbr" || config.passName == "icall" ||
	    config.passName == "indgv") {
		static const char* Common[] = {
			"prob", "maxSites", "max", "sites", "level", "scope", "mode", "cache",
			"stateful", "budget", "budgetmax", "budgetmultiplier"
		};
		static const char* BranchCall[] = {"loops"};
		static const char* CallOnly[] = {"external", "local"};
		for (const auto& KV : config.params) {
			bool Known = std::any_of(std::begin(Common), std::end(Common),
				[&](const char* Key) { return KV.first == Key; });
			if (config.passName == "indbr" || config.passName == "icall")
				Known |= std::any_of(std::begin(BranchCall), std::end(BranchCall),
					[&](const char* Key) { return KV.first == Key; });
			if (config.passName == "icall")
				Known |= std::any_of(std::begin(CallOnly), std::end(CallOnly),
					[&](const char* Key) { return KV.first == Key; });
			if (!Known) {
				errs() << "Error: unknown parameter '" << KV.first
				       << "' for pass '" << config.passName << "'\n";
				return false;
			}
		}
		if ((config.passName == "indbr" || config.passName == "indgv") &&
		    (config.params.count("mode") || config.params.count("cache"))) {
			errs() << "Warning: '" << config.passName
			       << "' ignores deprecated parameter mode/cache\n";
		}
	} else {
		static const std::unordered_map<std::string, std::vector<std::string>> Known = {
			{"mba", {"strategy", "preset", "prob", "depth", "maxdepth", "maxsites",
			         "budget", "budgetmax", "budgetmultiplier", "lineartermsmin",
			         "lineartermsmax", "termsmin", "termsmax", "enablenonlinear",
			         "nonlinearweight", "nonlinearprob", "enablelayered",
			         "layeredwindow", "layeredbudget", "enableinputzero", "inputzero",
			         "inputzeroweight", "inputzeroreplace", "inputzerocount",
			         "enablesle", "sle", "sleweight", "slecount", "slereplace",
			         "poly", "enablepoly"}},
			{"bcf", {"prob", "loop", "maxblocks", "max", "twin_clone", "twinclone",
			         "real_alt", "realalt", "budget", "budgetmax", "budgetmultiplier"}},
			{"flattening", {"minblocks", "maxblocks", "min", "max", "allowindirect",
			                "indirect", "hybrid", "opaquestate", "opaque",
			                "faketransitions", "fake", "fakecases", "fakecase",
			                "perdispatcherdomain", "domain", "obfuscatestateptr",
			                "stateptr", "ptr", "opaquealiasstateptr", "aliasptr",
			                "alias", "level", "dispatchers", "mba_state", "mbastate",
			                "budget", "budgetmax", "budgetmultiplier"}},
			{"split", {"num", "n", "budget", "budgetmax", "budgetmultiplier"}},
			{"substitution", {"loop", "maxsites", "max", "sites", "budget", "budgetmax", "budgetmultiplier"}},
			{"constenc", {"prob", "maxsites", "minabs", "encint", "encfp", "wrapmba",
			              "budget", "budgetmax", "budgetmultiplier"}},
			{"sdiff", {"prob", "slots", "maxsites", "max", "sites", "budget", "budgetmax", "budgetmultiplier"}},
			{"strenc", {"minlen", "minlength", "min", "aes", "keysplit", "cipher",
			            "skipfmt", "skipformat", "encfmt", "encryptformat",
			            "mode", "zeroize",
			            "budget", "budgetmax", "budgetmultiplier"}},
			{"vcall", {"prob", "maxsites", "max", "sites", "opaquevtablenames", "opaquenames",
			           "adddecoyentries", "decoys", "decoymin", "decoymax",
			           "varyindexpercallsite", "varyindex", "indexstrength",
			           "mergevtables", "merge", "encrypttable", "enctable",
			           "budget", "budgetmax", "budgetmultiplier"}},
			{"fw", {"prob", "maxsites", "depth", "times", "external",
			        "budget", "budgetmax", "budgetmultiplier"}},
			{"vm", {"preset", "minblocks", "maxblocks", "obfregidx", "encdispatch",
			        "encbytecode", "constinstream", "strongbytecode", "blindtargets",
			        "lazydecrypt", "hardened", "regencrypt", "rollingregkey",
			        "antidebug", "addispatchthreshold", "adhandlerthreshold",
			        "addispatchinterval", "adhandlerprob", "bindantidebug",
			        "handlervariants", "handlerdecoys", "nestedvm", "nestedvmopcodes",
			        "nestedvmhardened", "threaddispatch", "threadeddispatch",
			        "keyeddispatch", "superops", "randisa", "enginepoolsize",
			        "metamorphicengines", "perfnengine", "useaes",
			        "budget", "budgetmax", "budgetmultiplier"}},
			{"adec", {"prob", "maxsites", "strength", "indirectbr", "ibr",
			          "asmantidisasm", "asm", "stackpollution", "deadcodedecoys",
			          "decoy", "callobfuscation", "aliasconfusion", "alias",
			          "fakeloop", "loop", "rdtscstretch", "rdtsc", "constlaunder",
			          "clndr", "asmprob", "ibrprob", "decoyprob", "callprob",
			          "aliasprob", "fakeloopprob", "rdtscprob", "constlaunderprob",
			          "decoystrength", "stackstrength", "gadgets", "asminline",
			          "techniques", "categories", "budget", "budgetmax",
			          "budgetmultiplier"}},
			{"shield", {"maxsites", "volatile", "identity", "dse", "cfg",
			            "budget", "budgetmax", "budgetmultiplier"}},
			{"fmerge", {"group", "chunk", "c", "opaquesel", "opaque", "dispatch",
			            "mininsts", "min", "maxinsts", "max", "stripdbg",
			            "thunkaddrtaken", "thunk", "dissimilar", "dissim",
			            "laundersel", "launder", "budget", "budgetmax",
			            "budgetmultiplier"}},
			{"fpart", {"minblocks", "maxblocks", "mininsts", "maxinsts",
			           "budget", "budgetmax", "budgetmultiplier"}},
			{"foutline", {"prob", "maxsites", "mininsts", "maxinsts",
			              "budget", "budgetmax", "budgetmultiplier"}},
			{"outline", {"prob", "mininsts", "min_insts", "maxoutlines",
			             "max_outlines", "budget", "budgetmax", "budgetmultiplier"}},
			{"bogusfuncs", {"count", "prob", "budget", "budgetmax",
			                "budgetmultiplier"}},
			{"cmpobf", {"prob", "level", "budget", "budgetmax", "budgetmultiplier"}},
			{"rodatasplit", {"chunks", "prob", "budget", "budgetmax",
			                 "budgetmultiplier"}},
			{"varsplit", {"prob", "level", "budget", "budgetmax",
			              "budgetmultiplier"}},
			{"dataobf", {"chunks", "prob", "level", "budget", "budgetmax",
			             "budgetmultiplier"}},
			{"stackobf", {"prob", "framesize", "frame_size", "dynamicshift",
			              "dynamic_shift", "scatter", "decoys", "spperturb",
			              "sp_perturb", "budget", "budgetmax",
			              "budgetmultiplier"}},
			{"shuffle", {"prob", "maxsites", "budget", "budgetmax", "budgetmultiplier"}},
			{"structaccess", {"prob", "maxsites", "budget", "budgetmax", "budgetmultiplier"}},
			{"aliasaccess", {"prob", "maxsites", "budget", "budgetmax", "budgetmultiplier"}},
			{"bbdup", {"prob", "maxsites", "budget", "budgetmax", "budgetmultiplier"}},
		};
		auto It = Known.find(config.passName);
		if (It != Known.end()) {
			for (const auto &KV : config.params) {
				std::string Key = KV.first;
				for (char &C : Key)
					C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
				bool Found = false;
				for (const auto &Allowed : It->second)
					if (Allowed == Key) {
						Found = true;
						break;
					}
				if (!Found)
					errs() << "Warning: unknown parameter '" << KV.first
					       << "' for pass '" << config.passName << "'\n";
			}
		}
	}

	if (config.passName == "watermark") {
		static const char* Allowed[] = {
			"text", "msg", "value", "budget", "budgetmax", "budgetmultiplier"
		};
		unsigned TextKeys = 0;
		for (const auto& KV : config.params) {
			bool Known = std::any_of(std::begin(Allowed), std::end(Allowed),
				[&](const char* Key) { return KV.first == Key; });
			if (!Known) {
				errs() << "Error: unknown parameter '" << KV.first
				       << "' for pass 'watermark'\n";
				return false;
			}
			if (KV.first == "text" || KV.first == "msg" || KV.first == "value")
				++TextKeys;
		}
		if (TextKeys > 1) {
			errs() << "Error: watermark accepts only one of text, msg, or value\n";
			return false;
		}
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

	// Split only on top-level commas. Reject malformed nesting/quotes and
	// empty tokens instead of silently dropping malformed annotation pieces.
	std::vector<std::string> passSpecs;
	std::string current;
	int parenDepth = 0;
	char quote = 0;
	bool escaped = false;
	auto PushToken = [&]() -> bool {
		std::string Token = StringRef(current).trim().str();
		if (Token.empty()) {
			errs() << "Error parsing obfuscation annotation: empty pass token\n";
			return false;
		}
		passSpecs.push_back(std::move(Token));
		current.clear();
		return true;
	};

	for (char C : spec) {
		if (quote) {
			current += C;
			if (escaped) {
				escaped = false;
			} else if (C == '\\') {
				escaped = true;
			} else if (C == quote) {
				quote = 0;
			}
			continue;
		}
		if (C == '"' || C == '\'') {
			quote = C;
			current += C;
		} else if (C == '(') {
			++parenDepth;
			current += C;
		} else if (C == ')') {
			if (parenDepth == 0) {
				errs() << "Error parsing obfuscation annotation: unexpected ')'\n";
				return config;
			}
			--parenDepth;
			current += C;
		} else if (C == ',' && parenDepth == 0) {
			if (!PushToken())
				return config;
		} else {
			current += C;
		}
	}
	if (quote || parenDepth != 0) {
		errs() << "Error parsing obfuscation annotation: unterminated quote or unbalanced parentheses\n";
		return config;
	}
	if (!PushToken())
		return config;

	// Parse each pass specification. Budget overrides are legal standalone
	// key=value tokens and must not be misclassified as pass names.
	for (const auto& passSpec : passSpecs) {
		if (passSpec.find('(') == std::string::npos &&
		    passSpec.find('=') != std::string::npos) {
			std::unordered_map<std::string, std::string> Params;
			std::string Error;
			if (!parseParams(passSpec, Params, Error) || Params.size() != 1) {
				errs() << "Error parsing top-level annotation parameter: "
				       << Error << "\n";
				return ObfuscationConfig();
			}
			const auto& KV = *Params.begin();
			std::string Key = KV.first;
			std::transform(Key.begin(), Key.end(), Key.begin(),
			               [](unsigned char C) { return static_cast<char>(std::tolower(C)); });
			size_t Used = 0;
			unsigned long long Value = 0;
			try {
				Value = std::stoull(KV.second, &Used, 10);
				if (Used != KV.second.size() ||
				    Value > std::numeric_limits<unsigned>::max())
					throw std::out_of_range("budget value is outside the supported range");
			} catch (const std::exception& E) {
				errs() << "Error parsing top-level annotation parameter '"
				       << KV.first << "': " << E.what() << "\n";
				return ObfuscationConfig();
			}
			if (Key == "budget" || Key == "budgetmultiplier")
				config.budgetMultiplier = static_cast<unsigned>(Value);
			else if (Key == "budgetmax")
				config.budgetHardCap = static_cast<unsigned>(Value);
			else {
				errs() << "Error: unknown top-level annotation parameter '"
				       << KV.first << "'\n";
				return ObfuscationConfig();
			}
			continue;
		}

		PassConfig pc = parsePassConfig(passSpec);
		if (!pc.enabled || !validatePassConfig(pc))
			return ObfuscationConfig();
		if (pc.passName == "dataobf") {
			PassConfig RS;
			RS.passName = "rodatasplit";
			RS.enabled = true;
			PassConfig VS;
			VS.passName = "varsplit";
			VS.enabled = true;
			for (const auto& KV : pc.params) {
				std::string Key = KV.first;
				for (char& C : Key)
					C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
				if (Key == "chunks")
					RS.params["chunks"] = KV.second;
				else if (Key == "level")
					VS.params["level"] = KV.second;
				else if (Key == "prob") {
					RS.params["prob"] = KV.second;
					VS.params["prob"] = KV.second;
				} else if (Key == "budget" || Key == "budgetmax" ||
				           Key == "budgetmultiplier") {
					RS.params[Key] = KV.second;
					VS.params[Key] = KV.second;
				}
			}
			if (!validatePassConfig(RS) || !validatePassConfig(VS))
				return ObfuscationConfig();
			config.passes.push_back(std::move(RS));
			config.passes.push_back(std::move(VS));
			continue;
		}
		config.passes.push_back(std::move(pc));
	}




	// Also accept budget overrides nested in a pass parameter list for
	// backward compatibility. Parse the entire token and reject overflow.
	auto ParseBudget = [](StringRef Key, const std::string& Text,
	                      unsigned& Out) -> bool {
		if (Text.empty() || Text.front() == '-') {
			errs() << "Invalid budget value for " << Key << "\n";
			return false;
		}
		try {
			size_t Used = 0;
			unsigned long long Value = std::stoull(Text, &Used, 10);
			if (Used != Text.size() || Value > std::numeric_limits<unsigned>::max()) {
				errs() << "Invalid budget value for " << Key << ": " << Text << "\n";
				return false;
			}
			Out = static_cast<unsigned>(Value);
			return true;
		} catch (const std::exception& E) {
			errs() << "Invalid budget value for " << Key << ": " << E.what() << "\n";
			return false;
		}
	};
	for (const auto& pc : config.passes) {
		if (auto It = pc.params.find("budget"); It != pc.params.end() &&
		    !ParseBudget("budget", It->second, config.budgetMultiplier))
			return ObfuscationConfig();
		if (auto It = pc.params.find("budgetmax"); It != pc.params.end() &&
		    !ParseBudget("budgetMax", It->second, config.budgetHardCap))
			return ObfuscationConfig();
		if (auto It = pc.params.find("budgetmultiplier"); It != pc.params.end() &&
		    !ParseBudget("budgetMultiplier", It->second, config.budgetMultiplier))
			return ObfuscationConfig();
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

// ============================================================================
// Bogus control flow
// ============================================================================

BCFConfig BCFConfig::fromPassConfig(const PassConfig& pc) {
	BCFConfig cfg;
	cfg.enable = pc.enabled;

	auto getI = [&](const char* Key, int& Dst) {
		if (!pc.params.count(Key)) return;
		const std::string& S = pc.params.at(Key);
		size_t Consumed = 0;
		int Value = std::stoi(S, &Consumed, 10);
		if (Consumed != S.size())
			throw std::invalid_argument(std::string(Key) + " must be an integer");
		Dst = Value;
		};

	try {
		if (pc.params.count("prob")) {
			getI("prob", cfg.prob);
		}
		if (pc.params.count("loop")) {
			getI("loop", cfg.loop);
		}
		if (pc.params.count("maxBlocks")) {
			getI("maxBlocks", cfg.maxBlocks);
		} else if (pc.params.count("max")) {
			getI("max", cfg.maxBlocks);
		}
		auto parseBool = [&](const char* Key, bool& Out) {
			if (!pc.params.count(Key))
				return;
			std::string V = pc.params.at(Key);
			for (char& C : V)
				C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
			if (V == "1" || V == "true" || V == "yes" || V == "on")
				Out = true;
			else if (V == "0" || V == "false" || V == "no" || V == "off")
				Out = false;
			else
				throw std::invalid_argument(std::string(Key) + " must be a boolean");
		};
		parseBool("twin_clone", cfg.twinClone);
		parseBool("twinclone", cfg.twinClone);
		parseBool("real_alt", cfg.twinClone);
		parseBool("realalt", cfg.twinClone);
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
		const std::string& S = it->second;
		if (S.empty() || S[0] == '-')
			throw std::invalid_argument(std::string(Key) + " must be an unsigned integer");
		size_t Consumed = 0;
		unsigned long Value = std::stoul(S, &Consumed, 10);
		if (Consumed != S.size())
			throw std::invalid_argument(std::string(Key) + " must be an unsigned integer");
		Dst = (unsigned)Value;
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

		if (P.count("level")) {
			getU("level", cfg.Level);
			cfg.LevelExplicit = true;
		}
		if (P.count("dispatchers")) {
			getU("dispatchers", cfg.Dispatchers);
			cfg.DispatchersExplicit = true;
		}
		if (P.count("mba_state") || P.count("mbastate")) {
			bool V = false;
			if (P.count("mba_state")) getB("mba_state", V);
			else getB("mbastate", V);
			cfg.MbaState = V;
			cfg.MbaStateExplicit = true;
		}

	}
	catch (const std::exception& e) {
		errs() << "Error parsing Flattening parameters: " << e.what() << "\n";
		cfg.enable = false;
	}

	// Default behavior: if fake transitions are enabled but no fakeCases provided,
	// pick a small practical default.
	if (cfg.enable && cfg.FakeTransitions && cfg.FakeCases == 0)
		cfg.FakeCases = 2;

	if (cfg.enable && cfg.LevelExplicit) {
		if (!cfg.DispatchersExplicit) {
			if (cfg.Level <= 1)
				cfg.Dispatchers = 1;
			else if (cfg.Level == 2)
				cfg.Dispatchers = 2;
			else
				cfg.Dispatchers = 3;
		}
		if (!cfg.MbaStateExplicit)
			cfg.MbaState = cfg.Level >= 2;
	}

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

	if (LevelExplicit && (Level < 1 || Level > 3)) {
		errs() << "Flattening: Invalid Level " << Level
			<< " (must be 1..3)\n";
		return false;
	}

	if (DispatchersExplicit && (Dispatchers < 1 || Dispatchers > 4)) {
		errs() << "Flattening: Invalid Dispatchers " << Dispatchers
			<< " (must be 1..4)\n";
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

	auto getI = [&](const char* Key, int& Dst) {
		const std::string& S = pc.params.at(Key);
		size_t Consumed = 0;
		int Value = std::stoi(S, &Consumed, 10);
		if (Consumed != S.size())
			throw std::invalid_argument(std::string(Key) + " must be an integer");
		Dst = Value;
		};

	try {
		if (pc.params.count("num")) {
			getI("num", cfg.num);
		} else if (pc.params.count("n")) {
			getI("n", cfg.num);
		}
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
// Function partitioning (natural-loop outlining)
// ============================================================================

FunctionPartitioningConfig
FunctionPartitioningConfig::fromPassConfig(const PassConfig& pc) {
	FunctionPartitioningConfig cfg;
	cfg.enable = pc.enabled;

	std::unordered_map<std::string, std::string> P;
	P.reserve(pc.params.size());
	for (const auto& KV : pc.params)
		P[toLowerCopy(KV.first)] = KV.second;

	auto getU = [&](const char* Key, unsigned& Dst) {
		auto It = P.find(Key);
		if (It == P.end())
			return;
		size_t Consumed = 0;
		unsigned long Value = std::stoul(It->second, &Consumed, 10);
		if (Consumed != It->second.size() || Value > 100000UL)
			throw std::out_of_range(std::string(Key) + " is not a valid bounded integer");
		Dst = static_cast<unsigned>(Value);
	};

	try {
		getU("minblocks", cfg.minBlocks);
		getU("maxblocks", cfg.maxBlocks);
		getU("mininsts", cfg.minInsts);
		getU("maxinsts", cfg.maxInsts);
	} catch (const std::exception& E) {
		errs() << "fpart: invalid parameter: " << E.what()
		       << "; disabling pass for this function\n";
		cfg.enable = false;
	}
	return cfg;
}

bool FunctionPartitioningConfig::validate() const {
	if (!enable)
		return true;
	if (minBlocks < 2 || maxBlocks < minBlocks || maxBlocks > 256) {
		errs() << "fpart: block limits must satisfy 2 <= minBlocks <= "
		          "maxBlocks <= 256\n";
		return false;
	}
	if (minInsts == 0 || maxInsts < minInsts || maxInsts > 100000) {
		errs() << "fpart: instruction limits must satisfy 1 <= minInsts <= "
		          "maxInsts <= 100000\n";
		return false;
	}
	return true;
}



FunctionOutlineConfig
FunctionOutlineConfig::fromPassConfig(const PassConfig& pc) {
	FunctionOutlineConfig cfg;
	cfg.enable = pc.enabled;

	std::unordered_map<std::string, std::string> P;
	P.reserve(pc.params.size());
	for (const auto& KV : pc.params)
		P[toLowerCopy(KV.first)] = KV.second;

	try {
		if (P.count("prob")) {
			size_t Consumed = 0;
			cfg.prob = std::stoi(P.at("prob"), &Consumed, 10);
			if (Consumed != P.at("prob").size())
				throw std::invalid_argument("prob must be an integer");
		}
		auto getU = [&](const char* Key, unsigned& Dst, unsigned Limit) {
			auto It = P.find(Key);
			if (It == P.end())
				return;
			size_t Consumed = 0;
			unsigned long Value = std::stoul(It->second, &Consumed, 10);
			if (Consumed != It->second.size() || Value > Limit)
				throw std::out_of_range(std::string(Key) + " is not a bounded integer");
			Dst = static_cast<unsigned>(Value);
		};
		getU("maxsites", cfg.maxSites, 128);
		getU("mininsts", cfg.minInsts, 4096);
		getU("maxinsts", cfg.maxInsts, 4096);
	} catch (const std::exception& E) {
		errs() << "foutline: invalid parameter: " << E.what()
		       << "; disabling pass for this function\n";
		cfg.enable = false;
	}
	return cfg;
}

bool FunctionOutlineConfig::validate() const {
	if (!enable)
		return true;
	if (prob < 0 || prob > 100) {
		errs() << "foutline: prob must be between 0 and 100\n";
		return false;
	}
	if (maxSites > 128) {
		errs() << "foutline: maxSites must be 0..128\n";
		return false;
	}
	if (minInsts < 3 || maxInsts < minInsts || maxInsts > 4096) {
		errs() << "foutline: instruction limits must satisfy 3 <= minInsts <= maxInsts <= 4096\n";
		return false;
	}
	return true;
}

FuncOutlineConfig
FuncOutlineConfig::fromPassConfig(const PassConfig& pc) {
	FuncOutlineConfig cfg;
	cfg.enable = pc.enabled;

	std::unordered_map<std::string, std::string> P;
	P.reserve(pc.params.size());
	for (const auto& KV : pc.params)
		P[toLowerCopy(KV.first)] = KV.second;

	try {
		if (P.count("prob")) {
			size_t Consumed = 0;
			cfg.prob = std::stoi(P.at("prob"), &Consumed, 10);
			if (Consumed != P.at("prob").size())
				throw std::invalid_argument("prob must be an integer");
		}
		auto getU = [&](std::initializer_list<const char*> Keys, unsigned& Dst,
		                unsigned Limit) {
			for (const char* Key : Keys) {
				auto It = P.find(Key);
				if (It == P.end())
					continue;
				size_t Consumed = 0;
				unsigned long Value = std::stoul(It->second, &Consumed, 10);
				if (Consumed != It->second.size() || Value > Limit)
					throw std::out_of_range(std::string(Key) + " is not a bounded integer");
				Dst = static_cast<unsigned>(Value);
				return;
			}
		};
		getU({"mininsts", "min_insts"}, cfg.minInsts, 4096);
		getU({"maxoutlines", "max_outlines"}, cfg.maxOutlines, 64);
	} catch (const std::exception& E) {
		errs() << "outline: invalid parameter: " << E.what()
		       << "; disabling pass for this function\n";
		cfg.enable = false;
	}
	return cfg;
}

bool FuncOutlineConfig::validate() const {
	if (!enable)
		return true;
	if (prob < 1 || prob > 100) {
		errs() << "outline: prob must be between 1 and 100\n";
		return false;
	}
	if (minInsts < 1 || minInsts > 4096) {
		errs() << "outline: min_insts must be in range 1..4096\n";
		return false;
	}
	if (maxOutlines < 1 || maxOutlines > 64) {
		errs() << "outline: max_outlines must be in range 1..64\n";
		return false;
	}
	return true;
}

BogusFuncsConfig
BogusFuncsConfig::fromPassConfig(const PassConfig& pc) {
	BogusFuncsConfig cfg;
	cfg.enable = pc.enabled;

	std::unordered_map<std::string, std::string> P;
	P.reserve(pc.params.size());
	for (const auto& KV : pc.params)
		P[toLowerCopy(KV.first)] = KV.second;

	try {
		if (P.count("prob")) {
			size_t Consumed = 0;
			cfg.prob = std::stoi(P.at("prob"), &Consumed, 10);
			if (Consumed != P.at("prob").size())
				throw std::invalid_argument("prob must be an integer");
		}
		if (P.count("count")) {
			size_t Consumed = 0;
			unsigned long Value = std::stoul(P.at("count"), &Consumed, 10);
			if (Consumed != P.at("count").size() || Value > 16)
				throw std::out_of_range("count is not a bounded integer");
			cfg.count = static_cast<unsigned>(Value);
		}
	} catch (const std::exception& E) {
		errs() << "bogusfuncs: invalid parameter: " << E.what()
		       << "; disabling pass for this function\n";
		cfg.enable = false;
	}
	return cfg;
}

bool BogusFuncsConfig::validate() const {
	if (!enable)
		return true;
	if (prob < 1 || prob > 100) {
		errs() << "bogusfuncs: prob must be between 1 and 100\n";
		return false;
	}
	if (count < 1 || count > 16) {
		errs() << "bogusfuncs: count must be in range 1..16\n";
		return false;
	}
	return true;
}

FunctionWrapperConfig
FunctionWrapperConfig::fromPassConfig(const PassConfig &pc) {
  FunctionWrapperConfig cfg;
  cfg.enable = pc.enabled;

  std::unordered_map<std::string, std::string> P;
  P.reserve(pc.params.size());
  for (const auto &KV : pc.params)
    P[toLowerCopy(KV.first)] = KV.second;

  try {
    if (P.count("prob")) {
      size_t Consumed = 0;
      cfg.prob = std::stoi(P.at("prob"), &Consumed, 10);
      if (Consumed != P.at("prob").size())
        throw std::invalid_argument("prob must be an integer");
    }

    auto getUnsigned = [&](const char *Key, unsigned &Dst,
                           unsigned Limit) {
      auto It = P.find(Key);
      if (It == P.end())
        return;
      size_t Consumed = 0;
      unsigned long Value = std::stoul(It->second, &Consumed, 10);
      if (Consumed != It->second.size() || Value > Limit)
        throw std::out_of_range(std::string(Key) +
                                " is outside its supported range");
      Dst = static_cast<unsigned>(Value);
    };

    getUnsigned("maxsites", cfg.maxSites, 100000);
    if (P.count("depth"))
      getUnsigned("depth", cfg.depth, 4);
    else
      getUnsigned("times", cfg.depth, 4);

    if (P.count("external")) {
      std::string External = toLowerCopy(P.at("external"));
      if (External == "include" || External == "1" || External == "true" ||
          External == "yes" || External == "on")
        cfg.includeExternal = true;
      else if (External == "skip" || External == "0" || External == "false" ||
               External == "no" || External == "off")
        cfg.includeExternal = false;
      else
        throw std::invalid_argument(
            "external must be include/skip (or yes/on/no/off/1/0/true/false)");
    }
  } catch (const std::exception &E) {
    errs() << "[fw] invalid parameter: " << E.what()
           << "; disabling pass for this function\n";
    cfg.enable = false;
  }

  return cfg;
}

bool FunctionWrapperConfig::validate() const {
  if (!enable)
    return true;
  if (prob < 0 || prob > 100) {
    errs() << "[fw] prob must be in range 0..100\n";
    return false;
  }
  if (maxSites > 100000) {
    errs() << "[fw] maxSites must be in range 0..100000\n";
    return false;
  }
  if (depth < 1 || depth > 4) {
    errs() << "[fw] depth must be in range 1..4\n";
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

	auto getI = [&](const char* Key, int& Dst) {
		const std::string& S = pc.params.at(Key);
		size_t Consumed = 0;
		int Value = std::stoi(S, &Consumed, 10);
		if (Consumed != S.size())
			throw std::invalid_argument(std::string(Key) + " must be an integer");
		Dst = Value;
		};
	auto getU = [&](const char* Key, unsigned& Dst) {
		const std::string& S = pc.params.at(Key);
		if (S.empty() || S[0] == '-')
			throw std::invalid_argument(std::string(Key) + " must be an unsigned integer");
		size_t Consumed = 0;
		unsigned long Value = std::stoul(S, &Consumed, 10);
		if (Consumed != S.size())
			throw std::invalid_argument(std::string(Key) + " must be an unsigned integer");
		Dst = (unsigned)Value;
		};

	try {
		if (pc.params.count("loop")) {
			getI("loop", cfg.loop);
		}
		if (pc.params.count("maxSites")) {
			getU("maxSites", cfg.maxSites);
		} else if (pc.params.count("max")) {
			getU("max", cfg.maxSites);
		} else if (pc.params.count("sites")) {
			getU("sites", cfg.maxSites);
		}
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
 // Shuffle independent operations
 // ============================================================================

ShuffleOperationsConfig
ShuffleOperationsConfig::fromPassConfig(const PassConfig& pc) {
	ShuffleOperationsConfig cfg;
	cfg.enable = pc.enabled;
	try {
		for (const auto& KV : pc.params) {
			std::string Key = toLowerCopy(KV.first);
			size_t Used = 0;
			if (Key == "prob") {
				unsigned long V = std::stoul(KV.second, &Used, 10);
				if (Used != KV.second.size() || V > 100)
					throw std::out_of_range("prob must be in 0..100");
				cfg.prob = static_cast<unsigned>(V);
			} else if (Key == "maxsites") {
				unsigned long V = std::stoul(KV.second, &Used, 10);
				if (Used != KV.second.size() || V > 10000)
					throw std::out_of_range("maxSites must be in 0..10000");
				cfg.maxSites = static_cast<unsigned>(V);
			}
		}
	} catch (const std::exception& E) {
		errs() << "[shuffle] invalid parameter: " << E.what()
		       << "; disabling pass for this function\n";
		cfg.enable = false;
	}
	return cfg;
}

bool ShuffleOperationsConfig::validate() const {
	if (!enable)
		return true;
	if (prob > 100 || maxSites > 10000) {
		errs() << "[shuffle] prob must be 0..100 and maxSites 0..10000\n";
		return false;
	}
	return true;
}


// ============================================================================
 // Struct field access
 // ============================================================================

StructAccessConfig StructAccessConfig::fromPassConfig(const PassConfig& pc) {
	StructAccessConfig cfg;
	cfg.enable = pc.enabled;
	try {
		for (const auto& KV : pc.params) {
			std::string Key = toLowerCopy(KV.first);
			size_t Used = 0;
			if (Key == "prob") {
				unsigned long V = std::stoul(KV.second, &Used, 10);
				if (Used != KV.second.size() || V > 100)
					throw std::out_of_range("prob must be in 0..100");
				cfg.prob = static_cast<unsigned>(V);
			} else if (Key == "maxsites") {
				unsigned long V = std::stoul(KV.second, &Used, 10);
				if (Used != KV.second.size() || V > 10000)
					throw std::out_of_range("maxSites must be in 0..10000");
				cfg.maxSites = static_cast<unsigned>(V);
			}
		}
	} catch (const std::exception& E) {
		errs() << "[structaccess] invalid parameter: " << E.what()
		       << "; disabling pass for this function\n";
		cfg.enable = false;
	}
	return cfg;
}

bool StructAccessConfig::validate() const {
	if (!enable)
		return true;
	if (prob > 100 || maxSites > 10000) {
		errs() << "[structaccess] prob must be 0..100 and maxSites 0..10000\n";
		return false;
	}
	return true;
}


// ============================================================================
 // Local pointer alias access
 // ============================================================================

AliasAccessConfig AliasAccessConfig::fromPassConfig(const PassConfig& pc) {
	AliasAccessConfig cfg;
	cfg.enable = pc.enabled;
	try {
		for (const auto& KV : pc.params) {
			std::string Key = toLowerCopy(KV.first);
			size_t Used = 0;
			if (Key == "prob") {
				unsigned long V = std::stoul(KV.second, &Used, 10);
				if (Used != KV.second.size() || V > 100)
					throw std::out_of_range("prob must be in 0..100");
				cfg.prob = static_cast<unsigned>(V);
			} else if (Key == "maxsites") {
				unsigned long V = std::stoul(KV.second, &Used, 10);
				if (Used != KV.second.size() || V > 10000)
					throw std::out_of_range("maxSites must be in 0..10000");
				cfg.maxSites = static_cast<unsigned>(V);
			}
		}
	} catch (const std::exception& E) {
		errs() << "[aliasaccess] invalid parameter: " << E.what()
		       << "; disabling pass for this function\n";
		cfg.enable = false;
	}
	return cfg;
}

bool AliasAccessConfig::validate() const {
	if (!enable)
		return true;
	if (prob > 100 || maxSites > 10000) {
		errs() << "[aliasaccess] prob must be 0..100 and maxSites 0..10000\n";
		return false;
	}
	return true;
}


// ============================================================================
// Basic block duplication
// ============================================================================

BasicBlockDuplicationConfig
BasicBlockDuplicationConfig::fromPassConfig(const PassConfig& pc) {
	BasicBlockDuplicationConfig cfg;
	cfg.enable = pc.enabled;
	try {
		for (const auto& KV : pc.params) {
			std::string Key = toLowerCopy(KV.first);
			size_t Used = 0;
			if (Key == "prob") {
				unsigned long V = std::stoul(KV.second, &Used, 10);
				if (Used != KV.second.size() || V > 100)
					throw std::out_of_range("prob must be in 0..100");
				cfg.prob = static_cast<unsigned>(V);
			} else if (Key == "maxsites") {
				unsigned long V = std::stoul(KV.second, &Used, 10);
				if (Used != KV.second.size() || V > 10000)
					throw std::out_of_range("maxSites must be in 0..10000");
				cfg.maxSites = static_cast<unsigned>(V);
			}
		}
	} catch (const std::exception& E) {
		errs() << "[bbdup] invalid parameter: " << E.what()
		       << "; disabling pass for this function\n";
		cfg.enable = false;
	}
	return cfg;
}

bool BasicBlockDuplicationConfig::validate() const {
	if (!enable)
		return true;
	if (prob > 100 || maxSites > 10000) {
		errs() << "[bbdup] prob must be 0..100 and maxSites 0..10000\n";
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

	auto getI = [&](const char* Key, int& Dst) {
		const std::string& S = pc.params.at(Key);
		size_t Consumed = 0;
		int Value = std::stoi(S, &Consumed, 10);
		if (Consumed != S.size())
			throw std::invalid_argument(std::string(Key) + " must be an integer");
		Dst = Value;
		};
	auto getU = [&](const char* Key, unsigned& Dst) {
		const std::string& S = pc.params.at(Key);
		if (S.empty() || S[0] == '-')
			throw std::invalid_argument(std::string(Key) + " must be an unsigned integer");
		size_t Consumed = 0;
		unsigned long Value = std::stoul(S, &Consumed, 10);
		if (Consumed != S.size())
			throw std::invalid_argument(std::string(Key) + " must be an unsigned integer");
		Dst = (unsigned)Value;
		};

	try {
		if (pc.params.count("prob")) {
			getI("prob", cfg.prob);
		}
		if (pc.params.count("maxSites")) {
			getU("maxSites", cfg.maxSites);
		}
		if (pc.params.count("minAbs")) {
			getU("minAbs", cfg.minAbs);
		}
		auto getBool = [&](const char *Key, bool &Dst) {
			auto It = pc.params.find(Key);
			if (It == pc.params.end())
				return;
			bool Value = false;
			if (!parseBoolLoose(It->second, Value))
				throw std::invalid_argument(std::string("invalid boolean for ") + Key);
			Dst = Value;
		};
		getBool("encInt", cfg.encInt);
		getBool("encFP", cfg.encFP);
		getBool("wrapMBA", cfg.wrapMBA);
		getBool("wrapMba", cfg.wrapMBA);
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

	// Normalize MBA parameter names locally. This keeps the public spelling
	// case-insensitive without changing the spelling contract of other passes.
	std::unordered_map<std::string, std::string> P;
	for (const auto& KV : pc.params) {
		std::string Key = toLowerCopy(KV.first);
		P.emplace(std::move(Key), KV.second);
	}

	static const char* Allowed[] = {
		"strategy", "preset", "prob", "depth", "maxdepth", "maxsites",
		"budget", "budgetmax", "budgetmultiplier",
		"lineartermsmin", "lineartermsmax", "termsmin", "termsmax",
		"enablenonlinear", "nonlinearweight", "nonlinearprob",
		"enablelayered", "layeredwindow", "layeredbudget",
		"enableinputzero", "inputzero", "inputzeroweight",
		"inputzeroreplace", "inputzerocount",
		"enablesle", "sle", "sleweight", "slecount", "slereplace",
		"poly", "enablepoly"
	};

	try {
		for (const auto& KV : P) {
			bool Known = std::any_of(std::begin(Allowed), std::end(Allowed),
				[&](const char* Name) { return KV.first == Name; });
			if (!Known)
				throw std::invalid_argument("unknown MBA parameter '" + KV.first + "'");
		}

		auto RejectAliasPair = [&](const char* A, const char* B) {
			if (P.count(A) && P.count(B))
				throw std::invalid_argument(std::string("use only one of '") +
					A + "' and '" + B + "'");
		};
		RejectAliasPair("depth", "maxdepth");
		RejectAliasPair("lineartermsmin", "termsmin");
		RejectAliasPair("lineartermsmax", "termsmax");
		RejectAliasPair("nonlinearweight", "nonlinearprob");
		// The enable and short-name aliases are equivalent switches.
		RejectAliasPair("enableinputzero", "inputzero");
		RejectAliasPair("enablesle", "sle");

		auto GetUInt = [&](const char* Key, unsigned& Dst) {
			auto It = P.find(Key);
			if (It == P.end()) return;
			if (It->second.empty() || It->second[0] == '-')
				throw std::invalid_argument(std::string(Key) + " must be an unsigned integer");
			size_t Used = 0;
			unsigned long long V = std::stoull(It->second, &Used, 10);
			if (Used != It->second.size() ||
			    V > std::numeric_limits<unsigned>::max())
				throw std::out_of_range(std::string(Key) + " is not a valid unsigned integer");
			Dst = static_cast<unsigned>(V);
		};
		auto GetInt = [&](const char* Key, int& Dst) {
			auto It = P.find(Key);
			if (It == P.end()) return;
			size_t Used = 0;
			long long V = std::stoll(It->second, &Used, 10);
			if (Used != It->second.size() ||
			    V < std::numeric_limits<int>::min() ||
			    V > std::numeric_limits<int>::max())
				throw std::out_of_range(std::string(Key) + " is not a valid integer");
			Dst = static_cast<int>(V);
		};
		auto GetBool = [&](const char* Key, bool& Dst) {
			auto It = P.find(Key);
			if (It == P.end()) return;
			bool Value = false;
			if (!parseBoolLoose(It->second, Value))
				throw std::invalid_argument(std::string("invalid boolean for ") + Key);
			Dst = Value;
		};

		// Presets are applied before explicit values, so explicit options win.
		if (P.count("strategy")) {
			std::string Strategy = toLowerCopy(P.at("strategy"));
			if (Strategy == "linear")
				cfg.linearOnly = true;
			else if (Strategy == "advanced" || Strategy == "default")
				cfg.linearOnly = false;
			else
				throw std::invalid_argument("strategy must be linear or advanced");
		}
		if (P.count("preset")) {
			std::string Preset = toLowerCopy(P.at("preset"));
			if (Preset == "light") {
				cfg.prob = 40; cfg.maxDepth = 1;
				cfg.enableNonLinear = false; cfg.enableLayered = false;
			} else if (Preset == "medium") {
				cfg.prob = 50; cfg.maxDepth = 2;
				cfg.enableNonLinear = true; cfg.nonLinearWeight = 20;
				cfg.enableLayered = true;
			} else if (Preset == "high") {
				cfg.prob = 60; cfg.maxDepth = 2;
				cfg.enableNonLinear = false; cfg.enableLayered = false;
				cfg.enableSle = true; cfg.sleReplace = true;
				cfg.sleWeight = 100; cfg.sleCount = 1;
				cfg.enablePoly = true;
			} else if (Preset == "max") {
				cfg.prob = 80; cfg.maxDepth = 3;
				cfg.enableNonLinear = true; cfg.nonLinearWeight = 40;
				cfg.enableLayered = true;
				cfg.enableSle = true; cfg.sleReplace = false;
				cfg.sleWeight = 100; cfg.sleCount = 2;
				cfg.enableInputZero = true; cfg.inputZeroWeight = 100;
				cfg.inputZeroCount = 2;
				cfg.enablePoly = true;
			} else {
				throw std::invalid_argument("preset must be light, medium, high, or max");
			}
		}

		GetInt("prob", cfg.prob);
		GetUInt("depth", cfg.maxDepth);
		GetUInt("maxdepth", cfg.maxDepth);
		GetUInt("maxsites", cfg.maxSites);
		GetUInt("lineartermsmin", cfg.linearTermsMin);
		GetUInt("lineartermsmax", cfg.linearTermsMax);
		GetUInt("termsmin", cfg.linearTermsMin);
		GetUInt("termsmax", cfg.linearTermsMax);
		GetBool("enablenonlinear", cfg.enableNonLinear);
		GetUInt("nonlinearweight", cfg.nonLinearWeight);
		GetUInt("nonlinearprob", cfg.nonLinearWeight);
		GetBool("enablelayered", cfg.enableLayered);
		GetUInt("layeredwindow", cfg.layeredWindow);
		GetUInt("layeredbudget", cfg.layeredBudget);
		GetBool("enableinputzero", cfg.enableInputZero);
		GetBool("inputzero", cfg.enableInputZero);
		GetUInt("inputzeroweight", cfg.inputZeroWeight);
		GetBool("inputzeroreplace", cfg.inputZeroReplace);
		GetUInt("inputzerocount", cfg.inputZeroCount);
		GetBool("enablesle", cfg.enableSle);
		GetBool("sle", cfg.enableSle);
		GetUInt("sleweight", cfg.sleWeight);
		GetUInt("slecount", cfg.sleCount);
		GetBool("slereplace", cfg.sleReplace);
		GetBool("poly", cfg.enablePoly);
		GetBool("enablepoly", cfg.enablePoly);
	} catch (const std::exception& E) {
		errs() << "Error parsing MBA parameters: " << E.what()
		       << "; disabling pass for this function\n";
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
	auto parseI = [](const std::string& S) {
		size_t Consumed = 0;
		int Value = std::stoi(S, &Consumed, 10);
		if (Consumed != S.size())
			throw std::invalid_argument("expected an integer, got '" + S + "'");
		return Value;
		};

	try {
		auto it = pc.params.find("prob");
		if (it != pc.params.end()) cfg.prob = parseI(it->second);
		it = pc.params.find("slots");
		if (it != pc.params.end()) cfg.slots = parseI(it->second);
		it = pc.params.find("maxSites");
		if (it != pc.params.end()) cfg.maxSites = parseI(it->second);
		else if ((it = pc.params.find("max")) != pc.params.end())
			cfg.maxSites = parseI(it->second);
		else if ((it = pc.params.find("sites")) != pc.params.end())
			cfg.maxSites = parseI(it->second);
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

	try {
		// minlen / minLength / min  � minimum string length
		for (StringRef key : {"minlen", "minlength", "min"}) {
			if (pc.params.count(key.str())) {
				cfg.minLength = std::stoi(pc.params.at(key.str()));
				break;
			}
		}

		// aes=0|1  � enable/disable AES-CTR. The explicit aes= knob opts out of the
		// chacha default entirely: aes=1 selects AES, aes=0 selects the XOR fallback.
		// cipher= below still overrides (it is parsed later).
		auto getBool = [&](const char* Key, bool& Out) {
			auto It = pc.params.find(Key);
			if (It == pc.params.end()) return;
			if (!parseBoolLoose(It->second, Out))
				throw std::invalid_argument(std::string("invalid boolean for ") + Key);
		};
		if (pc.params.count("aes")) {
			getBool("aes", cfg.useAES);
			cfg.useChaCha = false;
		}

		// keysplit=0|1  � split key across segments (default: 1)
		getBool("keysplit", cfg.keySplit);

		// cipher=chacha|aes|xor  (default: chacha, tableless). aes -> AES-128-CTR;
		// xor -> legacy single-byte fallback.
		if (pc.params.count("cipher")) {
			std::string v = toLowerCopy(pc.params.at("cipher"));
			if (v == "chacha")   { cfg.useChaCha = true;  cfg.useAES = true;  }
			else if (v == "aes") { cfg.useChaCha = false; cfg.useAES = true;  }
			else if (v == "xor") { cfg.useChaCha = false; cfg.useAES = false; }
			else throw std::invalid_argument("cipher must be chacha, aes, or xor");
		}

		// skipfmt / skipformat = 0|1 (default: 1) — preserve recognized printf
		// format directives. Ordinary percent text remains eligible.
		// encfmt / encryptformat is the inverse alias: encfmt=1 → skipFormat=false.
		auto boolParam = [&](std::initializer_list<const char*> keys,
		                     bool& out, bool invert) {
			for (const char* key : keys) {
				auto it = pc.params.find(key);
				if (it == pc.params.end()) continue;
				bool v = false;
				if (!parseBoolLoose(it->second, v)) {
					throw std::invalid_argument(std::string("invalid boolean for ") +
						key + ": " + it->second);
				}
				out = invert ? !v : v;
				return;
			}
		};
		boolParam({"skipfmt", "skipformat"}, cfg.skipFormat, false);
		boolParam({"encfmt", "encryptformat"}, cfg.skipFormat, true);

		if (pc.params.count("mode")) {
			std::string v = toLowerCopy(pc.params.at("mode"));
			if (v == "stack") cfg.stackMode = true;
			else if (v == "global") cfg.stackMode = false;
			else throw std::invalid_argument("mode must be global or stack");
		}
		if (pc.params.count("zeroize")) {
			getBool("zeroize", cfg.zeroize);
			cfg.zeroizeExplicit = true;
		} else {
			cfg.zeroize = cfg.stackMode;
		}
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

CmpObfConfig CmpObfConfig::fromPassConfig(const PassConfig& pc) {
	CmpObfConfig cfg;
	cfg.enable = pc.enabled;
	try {
		if (pc.params.count("prob")) {
			size_t Consumed = 0;
			cfg.prob = std::stoi(pc.params.at("prob"), &Consumed, 10);
			if (Consumed != pc.params.at("prob").size())
				throw std::invalid_argument("prob must be an integer");
		}
		if (pc.params.count("level")) {
			size_t Consumed = 0;
			unsigned long Value = std::stoul(pc.params.at("level"), &Consumed, 10);
			if (Consumed != pc.params.at("level").size())
				throw std::invalid_argument("level must be an integer");
			cfg.level = static_cast<unsigned>(Value);
		}
	} catch (const std::exception& E) {
		errs() << "cmpobf: invalid parameter: " << E.what()
		       << "; disabling pass for this function\n";
		cfg.enable = false;
	}
	return cfg;
}

bool CmpObfConfig::validate() const {
	if (!enable) return true;
	if (prob < 1 || prob > 100) {
		errs() << "cmpobf: prob must be between 1 and 100\n";
		return false;
	}
	if (level < 1 || level > 3) {
		errs() << "cmpobf: level must be in range 1..3\n";
		return false;
	}
	return true;
}

RodataSplitConfig RodataSplitConfig::fromPassConfig(const PassConfig& pc) {
	RodataSplitConfig cfg;
	cfg.enable = pc.enabled;
	try {
		if (pc.params.count("prob")) {
			size_t Consumed = 0;
			cfg.prob = std::stoi(pc.params.at("prob"), &Consumed, 10);
			if (Consumed != pc.params.at("prob").size())
				throw std::invalid_argument("prob must be an integer");
		}
		if (pc.params.count("chunks")) {
			size_t Consumed = 0;
			unsigned long Value = std::stoul(pc.params.at("chunks"), &Consumed, 10);
			if (Consumed != pc.params.at("chunks").size())
				throw std::invalid_argument("chunks must be an integer");
			cfg.chunks = static_cast<unsigned>(Value);
		}
	} catch (const std::exception& E) {
		errs() << "rodatasplit: invalid parameter: " << E.what()
		       << "; disabling pass\n";
		cfg.enable = false;
	}
	return cfg;
}

bool RodataSplitConfig::validate() const {
	if (!enable) return true;
	if (prob < 1 || prob > 100) {
		errs() << "rodatasplit: prob must be between 1 and 100\n";
		return false;
	}
	if (chunks < 2 || chunks > 8) {
		errs() << "rodatasplit: chunks must be in range 2..8\n";
		return false;
	}
	return true;
}

VarSplitConfig VarSplitConfig::fromPassConfig(const PassConfig& pc) {
	VarSplitConfig cfg;
	cfg.enable = pc.enabled;
	try {
		if (pc.params.count("prob")) {
			size_t Consumed = 0;
			cfg.prob = std::stoi(pc.params.at("prob"), &Consumed, 10);
			if (Consumed != pc.params.at("prob").size())
				throw std::invalid_argument("prob must be an integer");
		}
		if (pc.params.count("level")) {
			size_t Consumed = 0;
			unsigned long Value = std::stoul(pc.params.at("level"), &Consumed, 10);
			if (Consumed != pc.params.at("level").size())
				throw std::invalid_argument("level must be an integer");
			cfg.level = static_cast<unsigned>(Value);
		}
	} catch (const std::exception& E) {
		errs() << "varsplit: invalid parameter: " << E.what()
		       << "; disabling pass for this function\n";
		cfg.enable = false;
	}
	return cfg;
}

bool VarSplitConfig::validate() const {
	if (!enable) return true;
	if (prob < 1 || prob > 100) {
		errs() << "varsplit: prob must be between 1 and 100\n";
		return false;
	}
	if (level < 1 || level > 2) {
		errs() << "varsplit: level must be in range 1..2\n";
		return false;
	}
	return true;
}

static unsigned clampFrameSize(unsigned long Value) {
	if (Value < 256)
		Value = 256;
	if (Value > 16384)
		Value = 16384;
	Value = (Value + 15ul) & ~15ul;
	if (Value < 256)
		Value = 256;
	if (Value > 16384)
		Value = 16384;
	return static_cast<unsigned>(Value);
}

StackObfConfig StackObfConfig::fromPassConfig(const PassConfig& pc) {
	StackObfConfig cfg;
	cfg.enable = pc.enabled;

	std::unordered_map<std::string, std::string> P;
	P.reserve(pc.params.size());
	for (const auto& KV : pc.params)
		P[toLowerCopy(KV.first)] = KV.second;

	try {
		auto parseInt = [&](const char* Key, int& Dst) {
			auto It = P.find(Key);
			if (It == P.end())
				return;
			size_t Consumed = 0;
			Dst = std::stoi(It->second, &Consumed, 10);
			if (Consumed != It->second.size())
				throw std::invalid_argument(std::string(Key) + " must be an integer");
		};
		auto parseU = [&](std::initializer_list<const char*> Keys, unsigned& Dst) {
			for (const char* Key : Keys) {
				auto It = P.find(Key);
				if (It == P.end())
					continue;
				size_t Consumed = 0;
				unsigned long Value = std::stoul(It->second, &Consumed, 10);
				if (Consumed != It->second.size())
					throw std::invalid_argument(std::string(Key) + " must be an integer");
				Dst = static_cast<unsigned>(Value);
			}
		};
		auto parseB = [&](std::initializer_list<const char*> Keys, bool& Dst) {
			for (const char* Key : Keys) {
				auto It = P.find(Key);
				if (It == P.end())
					continue;
				bool V = false;
				if (!parseBoolLoose(It->second, V))
					throw std::invalid_argument(std::string(Key) + " must be 0 or 1");
				Dst = V;
			}
		};

		parseInt("prob", cfg.prob);
		unsigned Frame = cfg.frameSize;
		parseU({"framesize", "frame_size"}, Frame);
		cfg.frameSize = clampFrameSize(Frame);
		parseB({"dynamicshift", "dynamic_shift"}, cfg.dynamicShift);
		parseB({"scatter"}, cfg.scatter);
		parseU({"decoys"}, cfg.decoys);
		parseB({"spperturb", "sp_perturb"}, cfg.spPerturb);
	} catch (const std::exception& E) {
		errs() << "stackobf: invalid parameter: " << E.what()
		       << "; disabling pass for this function\n";
		cfg.enable = false;
	}
	return cfg;
}

bool StackObfConfig::validate() const {
	if (!enable) return true;
	if (prob < 0 || prob > 100) {
		errs() << "stackobf: prob must be between 0 and 100\n";
		return false;
	}
	if (frameSize < 256 || frameSize > 16384 || (frameSize % 16) != 0) {
		errs() << "stackobf: frame_size must be a 16-byte multiple in [256, 16384]\n";
		return false;
	}
	if (decoys > 16) {
		errs() << "stackobf: decoys must be in range 0..16\n";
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
		const std::string& S = it->second;
		if (S.empty() || S[0] == '-')
			throw std::invalid_argument(std::string(Key) + " must be an unsigned integer");
		size_t Consumed = 0;
		unsigned long Value = std::stoul(S, &Consumed, 10);
		if (Consumed != S.size())
			throw std::invalid_argument(std::string(Key) + " must be an unsigned integer");
		Dst = (unsigned)Value;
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
		if (pc.params.count("group"))
			cfg.group = pc.params.at("group");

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

	auto getI = [&](const char* Key, int& Dst) {
		const std::string& S = pc.params.at(Key);
		size_t Consumed = 0;
		int Value = std::stoi(S, &Consumed, 10);
		if (Consumed != S.size())
			throw std::invalid_argument(std::string(Key) + " must be an integer");
		Dst = Value;
		};
	auto getU = [&](const char* Key, unsigned& Dst) {
		const std::string& S = pc.params.at(Key);
		if (S.empty() || S[0] == '-')
			throw std::invalid_argument(std::string(Key) + " must be an unsigned integer");
		size_t Consumed = 0;
		unsigned long Value = std::stoul(S, &Consumed, 10);
		if (Consumed != S.size())
			throw std::invalid_argument(std::string(Key) + " must be an unsigned integer");
		Dst = (unsigned)Value;
		};

	try {
		if (pc.params.count("prob"))
			getI("prob", cfg.prob);
		if (pc.params.count("maxSites"))
			getU("maxSites", cfg.maxSites);
		if (pc.params.count("strength"))
			getU("strength", cfg.strength);

		// Individual toggles (0/1 or true/false)
		auto boolParam = [&](const char* key) -> std::optional<bool> {
			auto it = pc.params.find(key);
			if (it == pc.params.end()) return std::nullopt;
			bool Value = false;
			if (!parseBoolLoose(it->second, Value))
				throw std::invalid_argument(std::string("invalid boolean for ") + key);
			return Value;
		};

		if (auto v = boolParam("indirectBr"))      cfg.enableIndirectBr = *v;
		if (auto v = boolParam("asmAntiDisasm"))    cfg.enableAsmAntiDisasm = *v;
		if (auto v = boolParam("stackPollution"))   cfg.enableStackPollution = *v;
		if (auto v = boolParam("deadCodeDecoys"))   cfg.enableDeadCodeDecoys = *v;
		if (auto v = boolParam("callObfuscation"))  cfg.enableCallObfuscation = *v;
		if (auto v = boolParam("aliasConfusion"))   cfg.enableAliasConfusion = *v;
		if (auto v = boolParam("fakeLoop"))         cfg.enableFakeLoop = *v;
		if (auto v = boolParam("rdtscStretch"))     cfg.enableRdtscStretch = *v;
		if (auto v = boolParam("constLaunder"))     cfg.enableConstLaunder = *v;

		// Shorthand aliases
		if (auto v = boolParam("asm"))    cfg.enableAsmAntiDisasm = *v;
		if (auto v = boolParam("ibr"))    cfg.enableIndirectBr = *v;
		if (auto v = boolParam("decoy"))  cfg.enableDeadCodeDecoys = *v;
		if (auto v = boolParam("alias"))  cfg.enableAliasConfusion = *v;
		if (auto v = boolParam("loop"))   cfg.enableFakeLoop = *v;
		if (auto v = boolParam("rdtsc"))  cfg.enableRdtscStretch = *v;
		if (auto v = boolParam("clndr"))  cfg.enableConstLaunder = *v;

		// Per-technique probability overrides.
		if (pc.params.count("asmProb"))      getI("asmProb", cfg.asmProb);
		if (pc.params.count("ibrProb"))      getI("ibrProb", cfg.ibrProb);
		if (pc.params.count("decoyProb"))    getI("decoyProb", cfg.decoyProb);
		if (pc.params.count("callProb"))     getI("callProb", cfg.callProb);
		if (pc.params.count("aliasProb"))    getI("aliasProb", cfg.aliasProb);
		if (pc.params.count("fakeLoopProb")) getI("fakeLoopProb", cfg.fakeLoopProb);
		if (pc.params.count("rdtscProb"))    getI("rdtscProb", cfg.rdtscProb);
		if (pc.params.count("constLaunderProb"))
			getI("constLaunderProb", cfg.constLaunderProb);

		// Per-technique strength overrides.
		if (pc.params.count("decoyStrength"))
			getI("decoyStrength", cfg.decoyStrength);
		if (pc.params.count("stackStrength"))
			getI("stackStrength", cfg.stackStrength);

		// External gadget JSON path.
		if (pc.params.count("gadgets"))
			cfg.gadgetsFile = pc.params.at("gadgets");
		// Inline ad-hoc asm gadgets (';' separated raw bodies).
		if (pc.params.count("asmInline"))
			cfg.inlineAsm = pc.params.at("asmInline");

		// Technique / category filters (comma separated).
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
		if (pc.params.count("techniques"))
			cfg.techniquesAllowed = splitCsv(pc.params.at("techniques"));
		if (pc.params.count("categories"))
			cfg.categoriesAllowed = splitCsv(pc.params.at("categories"));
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

	std::unordered_map<std::string, std::string> P;
	P.reserve(pc.params.size());
	for (const auto &KV : pc.params)
		P[toLowerCopy(KV.first)] = KV.second;

	auto getUnsigned = [&](const char *Key, unsigned &Dst, unsigned Limit) {
		auto It = P.find(Key);
		if (It == P.end())
			return;
		size_t Consumed = 0;
		unsigned long Value = std::stoul(It->second, &Consumed, 10);
		if (Consumed != It->second.size() || Value > Limit)
			throw std::out_of_range(std::string(Key) + " is outside its supported range");
		Dst = static_cast<unsigned>(Value);
	};

	auto getBool = [&](const char *Key, bool &Dst) {
		auto It = P.find(Key);
		if (It == P.end())
			return;
		bool Value = false;
		if (!parseBoolLoose(It->second, Value))
			throw std::invalid_argument(std::string(Key) + " must be true/false or 1/0");
		Dst = Value;
	};

	try {
		if (P.count("prob")) {
			size_t Consumed = 0;
			cfg.prob = std::stoi(P.at("prob"), &Consumed, 10);
			if (Consumed != P.at("prob").size())
				throw std::invalid_argument("prob must be an integer");
		}
		if (P.count("maxsites"))
			getUnsigned("maxsites", cfg.maxSites, 100000);
		else if (P.count("max"))
			getUnsigned("max", cfg.maxSites, 100000);
		else
			getUnsigned("sites", cfg.maxSites, 100000);

		getBool("opaquevtablenames", cfg.opaqueVTableNames);
		getBool("opaquenames", cfg.opaqueVTableNames);
		getBool("adddecoyentries", cfg.addDecoyEntries);
		getBool("decoys", cfg.addDecoyEntries);
		getUnsigned("decoymin", cfg.decoyMin, 64);
		getUnsigned("decoymax", cfg.decoyMax, 64);

		getBool("varyindexpercallsite", cfg.varyIndexPerCallsite);
		getBool("varyindex", cfg.varyIndexPerCallsite);
		getUnsigned("indexstrength", cfg.indexStrength, 3);

		getBool("mergevtables", cfg.mergeVTables);
		getBool("merge", cfg.mergeVTables);
		getBool("encrypttable", cfg.encryptTable);
		getBool("enctable", cfg.encryptTable);
	}
	catch (const std::exception& E) {
		errs() << "Error parsing VirtualCall parameters: " << E.what()
		       << "; disabling pass\n";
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
	auto& P = pc.params;
	try {
		if (P.count("maxSites")) {
			const std::string& S = P.at("maxSites");
			size_t Consumed = 0;
			if (S.empty() || S[0] == '-')
				throw std::invalid_argument("maxSites must be an unsigned integer");
			unsigned long Value = std::stoul(S, &Consumed, 10);
			if (Consumed != S.size())
				throw std::invalid_argument("maxSites must be an unsigned integer");
			cfg.maxSites = static_cast<unsigned>(Value);
		}
		auto GetBool = [&](const char* Key, bool& Out) {
			auto It = P.find(Key);
			if (It == P.end()) return;
			if (!parseBoolLoose(It->second, Out))
				throw std::invalid_argument(std::string("invalid boolean for ") + Key);
		};
		GetBool("volatile", cfg.volatileBarriers);
		GetBool("identity", cfg.opaqueIdentities);
		GetBool("dse", cfg.deadStoreProtect);
		GetBool("cfg", cfg.cfgGuards);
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
// stub / exportstub
// ============================================================================

ExportStubConfig ExportStubConfig::fromPassConfig(const PassConfig& pc) {
	ExportStubConfig cfg;
	cfg.enable = pc.enabled;
	auto GetBool = [&](const char* Key, bool& Dst) {
		auto It = pc.params.find(Key);
		if (It == pc.params.end())
			return;
		bool V = false;
		if (!parseBoolLoose(It->second, V)) {
			errs() << "stub: invalid boolean for " << Key << "\n";
			cfg.enable = false;
			return;
		}
		Dst = V;
	};
	GetBool("exported", cfg.exportedOnly);
	GetBool("icall", cfg.composeICall);
	return cfg;
}

bool ExportStubConfig::validate() const { return true; }

// ============================================================================
// indbr / icall / indgv
// ============================================================================

IndirectSiteConfig IndirectSiteConfig::fromPassConfig(const PassConfig& pc,
	const char* passLabel) {
	IndirectSiteConfig cfg;
	cfg.enable = pc.enabled;
	bool probSet = false;
	bool sitesSet = false;
	try {
		auto GetInt = [&](const char* Key, int& Out) {
			auto It = pc.params.find(Key);
			if (It == pc.params.end()) return;
			size_t Used = 0;
			long long Value = std::stoll(It->second, &Used, 10);
			if (Used != It->second.size() ||
			    Value < std::numeric_limits<int>::min() ||
			    Value > std::numeric_limits<int>::max())
				throw std::invalid_argument(std::string(Key) + " must be an integer");
			Out = static_cast<int>(Value);
		};
		auto GetUInt = [&](const char* Key, unsigned& Out) {
			auto It = pc.params.find(Key);
			if (It == pc.params.end()) return;
			if (It->second.empty() || It->second[0] == '-')
				throw std::invalid_argument(std::string(Key) + " must be unsigned");
			size_t Used = 0;
			unsigned long long Value = std::stoull(It->second, &Used, 10);
			if (Used != It->second.size() ||
			    Value > std::numeric_limits<unsigned>::max())
				throw std::invalid_argument(std::string(Key) + " must be a bounded unsigned integer");
			Out = static_cast<unsigned>(Value);
		};

		GetInt("prob", cfg.prob);
		probSet = pc.params.count("prob") != 0;

		unsigned SiteKeys = static_cast<unsigned>(pc.params.count("maxSites") +
			pc.params.count("max") + pc.params.count("sites"));
		if (SiteKeys > 1)
			throw std::invalid_argument("use only one of maxSites, max, or sites");
		if (pc.params.count("maxSites"))
			GetUInt("maxSites", cfg.maxSites);
		else if (pc.params.count("max"))
			GetUInt("max", cfg.maxSites);
		else if (pc.params.count("sites"))
			GetUInt("sites", cfg.maxSites);
		sitesSet = SiteKeys != 0;

		GetUInt("level", cfg.level);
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

		std::string Scope;
		if (pc.params.count("scope"))
			Scope = pc.params.at("scope");
		for (char& C : Scope)
			C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
		if (!Scope.empty() && Scope != "function" && Scope != "fn" &&
		    Scope != "module" && Scope != "mod")
			throw std::invalid_argument("scope must be function or module");
		cfg.moduleScope = (Scope == "module" || Scope == "mod");
	} catch (const std::exception& E) {
		errs() << "Error parsing " << passLabel << " parameters: " << E.what()
		       << "; disabling pass\n";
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