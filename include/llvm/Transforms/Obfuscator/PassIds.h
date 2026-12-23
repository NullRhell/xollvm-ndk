#pragma once 

#include <string>
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"


namespace llvm::obf {


	inline llvm::ArrayRef<llvm::StringRef> allCanonicalPassIds() {
		static constexpr llvm::StringRef Ids[] = {
			"flattening", "bcf", "split", "fpart", "substitution", "mba", "fw", "vcall",
			"strenc", "aes_stub", "sdiff", "adec", "shield", "vm", "constenc",
			 "fmerge", "indbr", "icall", "indgv", "shuffle", "structaccess", "aliasaccess", "bbdup", "foutline",
			 "watermark", "stub", "outline", "bogusfuncs",
			 "cmpobf", "rodatasplit", "varsplit", "dataobf", "stackobf"
		};
		return Ids;
	}

	inline std::string normalizePassId(llvm::StringRef In) {
		std::string S = In.lower();
		if (S == "sdiff")
			return "sdiff";
		if (S == "flattening" || S == "fla")
			return "flattening";
		if (S == "substitution" || S == "sub")
			return "substitution";
		if (S == "shuffle" || S == "shuffleops" || S == "shuffle-ops")
			return "shuffle";
		if (S == "structaccess" || S == "struct-access" || S == "fieldaccess")
			return "structaccess";
		if (S == "aliasaccess" || S == "alias-access" || S == "alias")
			return "aliasaccess";
		if (S == "bbdup" || S == "bb-dup" || S == "blockdup")
			return "bbdup";
		if (S == "foutline" || S == "function-outline" ||
		    S == "functionoutline")
			return "foutline";
		if (S == "outline" || S == "funcoutline" || S == "func-outline" ||
		    S == "func_outline")
			return "outline";
		if (S == "bogusfuncs" || S == "bogusfunc" || S == "bogus-funcs" ||
		    S == "bogus-func" || S == "bogus_funcs")
			return "bogusfuncs";
		if (S == "stub" || S == "exportstub" || S == "export-stub" ||
		    S == "export_stub")
			return "stub";
		if (S == "mba")
			return "mba";
		if (S == "bcf")
			return "bcf";
		if (S == "split")
			return "split";
		if (S == "fpart" || S == "function-partitioning" ||
		    S == "functionpartitioning" || S == "partition")
			return "fpart";
		if (S == "fw" || S == "functionwrapper" || S == "function-wrapper" || S == "funcwrap")
			return "fw";
		if (S == "vcall")
			return "vcall";
		if (S == "strenc")
			return "strenc";
		if (S == "aes_stub" || S == "strenc_stub" || S == "strenc-stub")
			return "aes_stub";
		if (S == "adec" || S == "antidecompiler" || S == "anti-decompiler")
			return "adec";
		if (S == "shield" || S == "antiopt" || S == "anti-opt")
			return "shield";
		if (S == "vm" || S == "virtualize" || S == "virt")
			return "vm";
		if (S == "constenc" || S == "cenc" || S == "numenc")
			return "constenc";
		if (S == "fmerge" || S == "funcmerge" || S == "merge")
			return "fmerge";
		if (S == "indbr" || S == "ibr" || S == "indirectbr" || S == "indirect-br")
			return "indbr";
		if (S == "icall" || S == "indirectcall" || S == "indirect-call" ||
		    S == "callhiding" || S == "call-hiding" || S == "callhide")
			return "icall";
		if (S == "indgv" || S == "indirectgv" || S == "indirect-global" || S == "gvind")
			return "indgv";
		if (S == "watermark" || S == "wm" || S == "mark")
			return "watermark";
		if (S == "cmpobf" || S == "cmp-obf" || S == "cmp")
			return "cmpobf";
		if (S == "rodatasplit" || S == "rodata-split" || S == "rodata_split")
			return "rodatasplit";
		if (S == "varsplit" || S == "var-split" || S == "var_split")
			return "varsplit";
		if (S == "dataobf" || S == "data-obf" || S == "data_obf")
			return "dataobf";
		if (S == "stackobf" || S == "stack-obf" || S == "stackframe")
			return "stackobf";
		// Unknown stays unknown (validator will reject)
		return S;
	}

	inline bool isKnownCanonicalPassId(llvm::StringRef Canon) {
		for (auto P : allCanonicalPassIds())
			if (Canon == P) return true;

		return false;
	}

	inline bool isModuleOnlyPassId(llvm::StringRef Canon) {
		return Canon == "strenc" || Canon == "aes_stub" || Canon == "fmerge" ||
		       Canon == "rodatasplit";
	}
} // namespace llvm::obf