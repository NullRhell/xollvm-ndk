#include "llvm/Transforms/Obfuscator/FunctionWrapper.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Obfuscator/FunctionObfContextAnalysis.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/PassCtx.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include <cctype>
#include <exception>
#include <string>

using namespace llvm;

#define DEBUG_TYPE "fw"

namespace {

static bool isEligibleWrapperSite(CallBase* CB) {
	if (!CB || isa<CallBrInst>(CB))
		return false;
	if (!isa<CallInst>(CB) && !isa<InvokeInst>(CB))
		return false;
	if (CB->isInlineAsm() || CB->isMustTailCall())
		return false;
	if (CB->getNumOperandBundles() != 0)
		return false;

	Function* Callee = CB->getCalledFunction();
	if (!Callee || Callee->isIntrinsic() || Callee->isVarArg() ||
	    CB->getFunctionType()->isVarArg() || CB->getType()->isTokenTy())
		return false;
	if (Callee->getName().starts_with("llvm.") ||
	    Callee->getName().starts_with("__obf_") ||
	    Callee->getName().starts_with("__strenc") ||
	    Callee->getName().starts_with("__vm_"))
		return false;
	if (llvm::obf::isObfGenerated(*Callee) ||
	    Callee->hasFnAttribute(Attribute::Naked) ||
	    Callee->hasFnAttribute(Attribute::ReturnsTwice) ||
	    CB->hasFnAttr(Attribute::ReturnsTwice))
		return false;

	// Do not forward ABI modes whose stack-frame ownership is tied to the
	// original call site. In particular, inalloca/preallocated/swifterror
	// arguments cannot safely be relayed through an extra wrapper frame.
	auto HasUnsupportedABIAttr = [](AttributeSet Attrs) {
		return Attrs.hasAttribute(Attribute::ByVal) ||
		       Attrs.hasAttribute(Attribute::StructRet) ||
		       Attrs.hasAttribute(Attribute::InAlloca) ||
		       Attrs.hasAttribute(Attribute::Preallocated) ||
		       Attrs.hasAttribute(Attribute::SwiftSelf) ||
		       Attrs.hasAttribute(Attribute::SwiftAsync) ||
		       Attrs.hasAttribute(Attribute::SwiftError);
	};
	for (unsigned I = 0; I < CB->arg_size(); ++I) {
		if (HasUnsupportedABIAttr(CB->getAttributes().getParamAttrs(I)) ||
		    HasUnsupportedABIAttr(Callee->getAttributes().getParamAttrs(I)))
			return false;
	}
	return true;
}

static AttributeList getWrapperABIAttributes(CallBase& CB) {
	SmallVector<AttributeSet, 8> ParamAttrs;
	ParamAttrs.reserve(CB.arg_size());
	for (unsigned I = 0; I < CB.arg_size(); ++I)
		ParamAttrs.push_back(CB.getAttributes().getParamAttrs(I));

	// Copy ABI-relevant return/parameter attributes, but not optimization
	// promises that describe the original callee rather than this wrapper.
	return AttributeList::get(CB.getContext(), AttributeSet(),
		CB.getAttributes().getRetAttrs(), ParamAttrs);
}

static Function* createWrapper(Function& Owner, CallBase& OriginalCall,
	Value* Target, unsigned SiteIndex, unsigned Layer) {
	Module& M = *Owner.getParent();
	LLVMContext& C = M.getContext();
	FunctionType* FT = OriginalCall.getFunctionType();

	std::string Name = ".fw." + Owner.getName().str() + "." +
		std::to_string(SiteIndex) + "." + std::to_string(Layer);
	while (M.getFunction(Name))
		Name += ".x";

	Function* Wrapper = Function::Create(
		FT, GlobalValue::PrivateLinkage, Name, M);
	Wrapper->setCallingConv(OriginalCall.getCallingConv());
	Wrapper->setAttributes(getWrapperABIAttributes(OriginalCall));
	Wrapper->addFnAttr(Attribute::NoInline);
	Wrapper->addFnAttr(Attribute::OptimizeNone);
	llvm::obf::markObfGenerated(*Wrapper);

	BasicBlock* Entry = BasicBlock::Create(C, "entry", Wrapper);
	IRBuilder<> B(Entry);
	SmallVector<Value*, 8> Args;
	Args.reserve(Wrapper->arg_size());
	for (Argument& Arg : Wrapper->args())
		Args.push_back(&Arg);

	CallInst* Forward = B.CreateCall(FT, Target, Args, "fw.forward");
	Forward->setCallingConv(OriginalCall.getCallingConv());
	Forward->setAttributes(OriginalCall.getAttributes());
	Forward->setDebugLoc(OriginalCall.getDebugLoc());

	if (FT->getReturnType()->isVoidTy())
		B.CreateRetVoid();
	else
		B.CreateRet(Forward);

	return Wrapper;
}

} // namespace

PreservedAnalyses FunctionWrapperPass::run(
	Function& F, FunctionAnalysisManager& AM) {
	if (F.isDeclaration() || llvm::obf::isObfGenerated(F) ||
	    F.hasFnAttribute(Attribute::Naked))
		return PreservedAnalyses::all();

	llvm::obf::FuncPassCtx Ctx(F, AM, "fw");
	auto PC = Ctx.OC.getPassConfig("fw");
	if (!PC || !PC->enabled)
		return PreservedAnalyses::all();

	int Prob = 30;
	unsigned MaxSites = 0;
	unsigned Depth = 2;
	bool IncludeExternal = true;
	try {
		if (PC->params.count("prob"))
			Prob = std::stoi(PC->params.at("prob"));
		if (PC->params.count("maxSites"))
			MaxSites = static_cast<unsigned>(std::stoul(PC->params.at("maxSites")));
		else if (PC->params.count("max"))
			MaxSites = static_cast<unsigned>(std::stoul(PC->params.at("max")));
		if (PC->params.count("depth"))
			Depth = static_cast<unsigned>(std::stoul(PC->params.at("depth")));
		else if (PC->params.count("times"))
			Depth = static_cast<unsigned>(std::stoul(PC->params.at("times")));
		if (PC->params.count("external")) {
			std::string External = PC->params.at("external");
			for (char& Ch : External)
				Ch = static_cast<char>(std::tolower(static_cast<unsigned char>(Ch)));
			if (External == "skip" || External == "0" || External == "false")
				IncludeExternal = false;
			else if (External != "include" && External != "1" && External != "true") {
				errs() << "[fw] " << F.getName()
				       << ": invalid external value '" << External
				       << "' (expected include or skip)\n";
				return PreservedAnalyses::all();
			}
		}
	} catch (const std::exception& E) {
		errs() << "[fw] " << F.getName() << ": invalid configuration: "
		       << E.what() << "\n";
		return PreservedAnalyses::all();
	}

	if (Prob < 0 || Prob > 100 || MaxSites > 100000 || Depth < 1 || Depth > 8) {
		errs() << "[fw] " << F.getName()
		       << ": invalid config (prob=0..100, maxSites=0..100000, depth=1..8)\n";
		return PreservedAnalyses::all();
	}
	if (Prob == 0)
		return PreservedAnalyses::all();

	llvm::obf::Rng SelectRng = Ctx.R.fork("select");
	SmallVector<CallBase*, 32> Sites;
	for (BasicBlock& BB : F) {
		for (Instruction& I : BB) {
			auto* CB = dyn_cast<CallBase>(&I);
			if (!isEligibleWrapperSite(CB))
				continue;
			Function* Callee = CB->getCalledFunction();
			if (!IncludeExternal && Callee->isDeclaration())
				continue;
			if (SelectRng.range(100) >= static_cast<uint32_t>(Prob))
				continue;
			Sites.push_back(CB);
			if (MaxSites && Sites.size() >= MaxSites)
				break;
		}
		if (MaxSites && Sites.size() >= MaxSites)
			break;
	}

	if (Sites.empty())
		return PreservedAnalyses::all();

	unsigned SiteIndex = 0;
	for (CallBase* CB : Sites) {
		Function* OriginalCallee = CB->getCalledFunction();
		if (!OriginalCallee)
			continue;

		Value* Target = OriginalCallee;
		for (unsigned Layer = 0; Layer < Depth; ++Layer)
			Target = createWrapper(F, *CB, Target, SiteIndex, Layer);
		CB->setCalledOperand(Target);
		++SiteIndex;
	}

	if (ObfVerbose)
		errs() << "[fw] " << F.getName() << ": wrapped " << Sites.size()
		       << " call site(s), depth=" << Depth
		       << ", external=" << (IncludeExternal ? "include" : "skip") << "\n";

	return PreservedAnalyses::none();
}
